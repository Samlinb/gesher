/*
 * Copyright (C) 2017, 2024 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// Gesher: hwui's RenderThread for Windows (docs/angle.md, ADR 0030).
//
// frameworks/base/libs/hwui/platform/host/renderthread/RenderThread.cpp (the
// host's: no vsync source, no GPU) with the OpenGL half of the device's
// renderthread/RenderThread.cpp: an EglManager, and a GrDirectContext over
// ANGLE (GrGLMakeNativeInterface, compat/hwui/gl/GrGLMakeNativeInterface_angle.cc)
// for the SkiaGL pipeline, made on first use by requireGlContext. The device's
// CacheManager GPU budget (CacheManager::configureContext/reset) is not
// there on the host: Ganesh keeps its default resource cache limit.
// Vulkan is not built.

#include "renderthread/RenderThread.h"
#include "renderthread/CanvasContext.h"
#include "DamageAccumulator.h"
#include "TreeInfo.h"
#include "surface_refresh.h"
#include <atomic>
#include <map>

#include <android-base/properties.h>
#include <include/core/SkGraphics.h>
#include <include/gpu/ganesh/GrDirectContext.h>
#include <include/gpu/ganesh/GrContextOptions.h>
#include <include/gpu/ganesh/gl/GrGLDirectContext.h>
#include <include/gpu/ganesh/gl/GrGLInterface.h>

#include "DeviceInfo.h"
#include "Properties.h"
#include "gr_context_options.h"
#include "Readback.h"
#include "renderstate/RenderState.h"
#include "renderthread/EglManager.h"
#include "renderthread/VulkanManager.h"

namespace gesher::hwui {
using namespace android::uirenderer;
using namespace android::uirenderer::renderthread;

// CanvasContext calls removeFrameCallback on the render thread before
// preparing any new tree, pausing, stopping, losing its surface or dying.
// Never pass a CanvasContext pointer to a producer or capture it in a task.
struct RedrawTarget { CanvasContext* context; };
static thread_local bool on_render_thread;
// The process singleton is never destroyed (see getInstance below).
static std::atomic<RenderThread*> renderer{nullptr};
static thread_local std::map<IFrameCallback*, std::shared_ptr<RedrawTarget>> targets;

void SurfaceRefresh::BindCurrent() {
    if (!on_render_thread) return;
    auto* context = CanvasContext::getActiveContext();
    if (!context || context->isStopped()) return;
    std::lock_guard lock(mutex_);
    if (detached_) return;
    auto& target = targets[context];
    if (!target) target = std::make_shared<RedrawTarget>(RedrawTarget{context});
    target_ = target;
}

void SurfaceRefresh::Request() {
    {
        std::lock_guard lock(mutex_);
        if (queued_ || target_.expired()) return;
        queued_ = true;
    }
    renderer.load()->queue().post([self = shared_from_this()] {
        std::shared_ptr<RedrawTarget> current;
        {
            std::lock_guard lock(self->mutex_);
            self->queued_ = false;
            if (self->detached_) return;
            // A UI traversal may have rebound this consumer while its task
            // was waiting. Use only the binding that is live at dispatch.
            current = self->target_.lock();
        }
        if (!current) return;
        auto* context = current->context;
        if (context->isStopped() || !context->getRenderPipeline()->isSurfaceReady() ||
            !context->makeCurrent()) return;
        const auto size = context->getNextFrameSize();
        if (size.isEmpty() || size.width() == INT32_MAX || size.height() == INT32_MAX) return;
        // As in CanvasContext::prepareAndDraw, use only the committed tree.
        // A SurfaceView's pixels changed without a Java RenderNode mutation.
        auto& clock = renderer.load()->timeLord();
        const auto vsync = clock.computeFrameTimeNanos();
        int64_t frame[UI_THREAD_FRAME_INFO_SIZE]{};
        UiFrameInfoBuilder(frame).addFlag(FrameInfoFlags::RTAnimation)
                .setVsync(vsync, vsync, clock.lastVsyncId(), clock.lastFrameDeadline(),
                          clock.frameIntervalNanos());
        TreeInfo info(TreeInfo::MODE_RT_ONLY, *context);
        context->prepareTree(info, frame, systemTime(SYSTEM_TIME_MONOTONIC), nullptr);
        if (info.out.skippedFrameReason) {
            context->waitOnFences();
            // prepareTree cancels the callback even when the last vsync
            // already has a frame. No drawable runs to renew it in that case.
            // Keep the committed binding for the next video frame only when
            // the surface remains ready. Never resurrect stopped contexts.
            if (*info.out.skippedFrameReason == SkippedFrameReason::AlreadyDrawn &&
                !context->isStopped() && context->getRenderPipeline()->isSurfaceReady()) {
                targets.try_emplace(context, current);
            }
            return;
        }
        info.damageAccumulator->dirty(0, 0, size.width(), size.height());
        context->draw(false);
    });
}
}  // namespace gesher::hwui

namespace android {
namespace uirenderer {
namespace renderthread {

static bool gHasRenderThreadInstance = false;
static JVMAttachHook gOnStartHook = nullptr;

bool RenderThread::hasInstance() {
    return gHasRenderThreadInstance;
}

void RenderThread::setOnStartHook(JVMAttachHook onStartHook) {
    LOG_ALWAYS_FATAL_IF(hasInstance(), "can't set an onStartHook after we've started...");
    gOnStartHook = onStartHook;
}

JVMAttachHook RenderThread::getOnStartHook() {
    return gOnStartHook;
}

RenderThread& RenderThread::getInstance() {
    [[clang::no_destroy]] static sp<RenderThread> sInstance = []() {
        sp<RenderThread> thread = sp<RenderThread>::make();
        thread->start("RenderThread");
        return thread;
    }();
    gHasRenderThreadInstance = true;
    return *sInstance;
}

RenderThread::RenderThread()
        : ThreadBase()
        , mVsyncSource(nullptr)
        , mVsyncRequested(false)
        , mFrameCallbackTaskPending(false)
        , mRenderState(nullptr)
        , mEglManager(nullptr)
        , mFunctorManager(WebViewFunctorManager::instance())
        , mGlobalProfileData(mJankDataMutex) {
    Properties::load();
}

RenderThread::~RenderThread() {}

void RenderThread::initThreadLocals() {
    mEglManager = new EglManager();
    mRenderState = new RenderState(*this);
    mCacheManager = new CacheManager(*this);
}

// As on a device (renderthread/RenderThread.cpp), less the CacheManager's
// context configuration (its persistent shader cache is device-only).
void RenderThread::requireGlContext() {
    if (mEglManager->hasEglContext()) {
        return;
    }
    mEglManager->initialize();

    sk_sp<const GrGLInterface> glInterface = GrGLMakeNativeInterface();
    LOG_ALWAYS_FATAL_IF(!glInterface.get(), "No OpenGL ES interface over ANGLE");

    GrContextOptions options;
    initGrContextOptions(options);
    sk_sp<GrDirectContext> grContext(GrDirectContexts::MakeGL(std::move(glInterface), options));
    LOG_ALWAYS_FATAL_IF(!grContext.get(), "GrDirectContexts::MakeGL failed over ANGLE");
    setGrContext(grContext);
}

void RenderThread::requireVkContext() {}

void RenderThread::initGrContextOptions(GrContextOptions& options) {
    gesher::hwui::InitGaneshContextOptions(options);
}

void RenderThread::destroyRenderingContext() {
    mFunctorManager.onContextDestroyed();
    if (Properties::getRenderPipelineType() == RenderPipelineType::SkiaGL &&
        mEglManager->hasEglContext()) {
        setGrContext(nullptr);
        mEglManager->destroy();
    }
}

VulkanManager& RenderThread::vulkanManager() {
    return *mVkManager;
}

void RenderThread::dumpGraphicsMemory(int fd, bool includeProfileData) {}

void RenderThread::getMemoryUsage(size_t* cpuUsage, size_t* gpuUsage) {}

Readback& RenderThread::readback() {
    if (!mReadback) {
        mReadback = new Readback(*this);
    }

    return *mReadback;
}

void RenderThread::setGrContext(sk_sp<GrDirectContext> context) {
    if (mGrContext) {
        mRenderState->onContextDestroyed();
        mGrContext->releaseResourcesAndAbandonContext();
    }
    mGrContext = std::move(context);
    if (mGrContext) {
        DeviceInfo::setMaxTextureSize(mGrContext->maxRenderTargetSize());
    }
}

sk_sp<GrDirectContext> RenderThread::requireGrContext() {
    if (Properties::getRenderPipelineType() == RenderPipelineType::SkiaGL) {
        requireGlContext();
    }
    return mGrContext;
}

bool RenderThread::threadLoop() {
    gesher::hwui::on_render_thread = true;
    gesher::hwui::renderer.store(this);
    if (gOnStartHook) {
        gOnStartHook("RenderThread");
    }
    initThreadLocals();

    while (true) {
        waitForWork();
        processQueue();
        mCacheManager->onThreadIdle();
    }

    return false;
}

void RenderThread::postFrameCallback(IFrameCallback* callback) {}

bool RenderThread::removeFrameCallback(IFrameCallback* callback) {
    gesher::hwui::targets.erase(callback);
    return false;
}

void RenderThread::pushBackFrameCallback(IFrameCallback* callback) {}

sk_sp<Bitmap> RenderThread::allocateHardwareBitmap(SkBitmap& skBitmap) {
    return nullptr;
}

bool RenderThread::isCurrent() {
    return true;
}

void RenderThread::preload() {}

void RenderThread::trimMemory(TrimLevel level) {
    if (!mGrContext) return;
    // Adapted from frameworks/base/libs/hwui/renderthread/CacheManager.cpp.
    // AOSP CacheManager's device behavior, applied to the real host GL context.
    // The layoutlib CacheManager used by this build has no GPU context.
    mGrContext->flushAndSubmit(GrSyncCpu::kYes);
    if (level >= TrimLevel::BACKGROUND) {
        mGrContext->freeGpuResources();
        SkGraphics::PurgeAllCaches();
        destroyRenderingContext();
    } else if (level == TrimLevel::UI_HIDDEN) {
        const size_t gpuLimit = mGrContext->getResourceCacheLimit();
        const size_t fontLimit = SkGraphics::GetFontCacheLimit();
        const auto& policy = mCacheManager->mMemoryPolicy;
        mGrContext->setResourceCacheLimit(gpuLimit * policy.backgroundRetentionPercent);
        SkGraphics::SetFontCacheLimit(fontLimit * policy.backgroundRetentionPercent);
        mGrContext->purgeUnlockedResources(policy.purgeScratchOnly
                ? GrPurgeResourceOptions::kScratchResourcesOnly
                : GrPurgeResourceOptions::kAllResources);
        mGrContext->setResourceCacheLimit(gpuLimit);
        SkGraphics::SetFontCacheLimit(fontLimit);
    }
}

void RenderThread::trimCaches(CacheTrimLevel level) {
    switch (level) {
        case CacheTrimLevel::FONT_CACHE:
            SkGraphics::PurgeFontCache();
            break;
        case CacheTrimLevel::RESOURCE_CACHE:
            SkGraphics::PurgeResourceCache();
            break;
        case CacheTrimLevel::ALL_CACHES:
            SkGraphics::PurgeAllCaches();
            if (mGrContext) {
                mGrContext->purgeUnlockedResources(GrPurgeResourceOptions::kAllResources);
            }
            break;
        default:
            break;
    }
}

} /* namespace renderthread */
} /* namespace uirenderer */
} /* namespace android */
