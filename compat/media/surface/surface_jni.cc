// Gesher media: surfaces whose frames hwui draws (docs/media.md "Video",
// ADR 0051): TextureView's SurfaceTexture and SurfaceView's surface, without
// a compositor.
//
//  - android.graphics.SurfaceTexture: a QueueSurface (queue_surface.h) for its
//    producer; each frame calls SurfaceTexture.postEventFromNative, so the
//    TextureView updates its layer and invalidates. Its GL side
//    (updateTexImage into the app's GL_TEXTURE_EXTERNAL_OES texture,
//    attach/detach, releaseTexImage, the transform and time stamp of the
//    latched frame) is surface_texture_gl.h's.
//  - TextureView's layer: HardwareRenderer.nCreateTextureLayer makes a
//    Gesher TextureLayer (not hwui's DeferredLayerUpdater, which needs the
//    device's ASurfaceTexture), TextureLayer's natives configure it, and
//    RecordingCanvas.nDrawTextureLayer records a drawable that draws the
//    SurfaceTexture's latest frame when the display list plays back, on the
//    CPU pipeline and on SkiaGL alike (a raster image).
//  - SurfaceView: its BLASTBufferQueue's Surface is a QueueSurface; the
//    SurfaceView draws the latest frame into the hole it punches
//    (frameworks/base patch 0300: SurfaceView.nativeGesherDrawSurface) and is
//    invalidated by each frame.
//  - android.view.Surface's nativeCreateFromSurfaceTexture and
//    nativeGetFromBlastBufferQueue, which the host's android_view_Surface.cpp
//    leaves out.
//  - The surfaces' side of android.view.Surface in Parcels
//    (compat/framework/surface_parcel.cc, surface_parcel_bridge.h).
//
// Registered from register_gesher_media (after hwui's and the device
// stand-ins' tables, which these replace in part). Compiled into hwui.

#include <jni.h>

#include <SkBitmap.h>
#include <SkCanvas.h>
#include <SkColorFilter.h>
#include <SkData.h>
#include <SkDrawable.h>
#include <SkImage.h>
#include <SkMatrix.h>
#include <SkPaint.h>
#include <SkRRect.h>
#include <SkSamplingOptions.h>

#include <GraphicsJNI.h>
#include <SkiaCanvas.h>
#include <android/graphics/canvas.h>
#include <android/native_window.h>
#include <android_runtime/android_view_Surface.h>
#include <hwui/Bitmap.h>
#include <hwui/Canvas.h>
#include <hwui/Paint.h>
#include <log/log.h>
#include <utils/LightRefBase.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>

#include <gesher/perf_trace.h>

#include "frame_invalidation.h"
#include "../../hwui/gl/surface_refresh.h"
#include "queue_surface.h"
#include "surface_parcel_bridge.h"
#include "surface_texture_gl.h"
#include "video_scaling.h"

#if defined(__x86_64__)
#define SYSV __attribute__((sysv_abi))
#elif defined(__aarch64__)
#define SYSV
#endif

// The device stand-ins' BLASTBufferQueue natives (compat/framework/device_standins.cc).
extern "C" {
SYSV jobject gesher_device_Blast_getSurface(JNIEnv* env, jobject, jlong ptr, jboolean handle);
SYSV void gesher_device_Blast_update(JNIEnv* env, jobject, jlong ptr, jlong surface_control,
                                     jlong width, jlong height, jint format);
}

using gesher::media::QueueSurface;
using gesher::media::SurfaceFrame;
using gesher::media::FrameInvalidation;

namespace {

JavaVM* gVm = nullptr;

JNIEnv* Env() {
  JNIEnv* env = nullptr;
  if (gVm == nullptr) return nullptr;
  if (gVm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_OK) return env;
  JavaVMAttachArgs args = {JNI_VERSION_1_6, const_cast<char*>("gesher-surface"), nullptr};
  if (gVm->AttachCurrentThreadAsDaemon(&env, &args) != JNI_OK) return nullptr;
  // Detached when the thread ends (ART aborts on a native thread that exits attached).
  struct Detacher {
    JavaVM* vm = nullptr;
    ~Detacher() {
      if (vm != nullptr) vm->DetachCurrentThread();
    }
  };
  static thread_local Detacher detacher;
  detacher.vm = gVm;
  return env;
}

// The latest frame of a surface as an image (made once per frame).
class FrameImages {
 public:
  sk_sp<SkImage> Get(const std::shared_ptr<const SurfaceFrame>& f) {
    std::lock_guard<std::mutex> lock(mu_);
    if (f == nullptr) {
      image_.reset();
      frame_ = nullptr;
      return nullptr;
    }
    // Frame numbers are local to a QueueSurface. A replacement surface may
    // publish the same number while owning completely different pixels.
    if (image_ != nullptr && frame_ == f.get()) return image_;
    auto* keep = new std::shared_ptr<const SurfaceFrame>(f);
    sk_sp<SkData> data = SkData::MakeWithProc(
        f->pixels.data(), f->pixels.size() * 4,
        [](const void*, void* context) { delete static_cast<std::shared_ptr<const SurfaceFrame>*>(context); },
        keep);
    SkImageInfo info = SkImageInfo::Make(f->width, f->height, kRGBA_8888_SkColorType, kPremul_SkAlphaType);
    image_ = SkImages::RasterFromData(info, std::move(data), static_cast<size_t>(f->width) * 4);
    // The image's SkData retains this frame, so its address cannot be reused
    // while it identifies a cache entry. Returned images keep their own owner.
    frame_ = image_ != nullptr ? f.get() : nullptr;
    return image_;
  }

 private:
  std::mutex mu_;
  sk_sp<SkImage> image_;
  const SurfaceFrame* frame_ = nullptr;
};

// --- SurfaceTexture -------------------------------------------------------------------------

struct SurfaceTextureState {
  android::sp<QueueSurface> surface;
  jobject weak_self = nullptr;  // global ref to the WeakReference
  // The GL side: the external texture updateTexImage latches frames into.
  std::unique_ptr<gesher::media::GlTextureConsumer> consumer;
  bool released = false;
};

struct {
  jfieldID surface_texture;  // SurfaceTexture.mSurfaceTexture
  jmethodID post_event;      // SurfaceTexture.postEventFromNative(WeakReference)
  jclass surface_texture_class;
  jmethodID post_invalidate;  // View.postInvalidate()
} gST;

SurfaceTextureState* StateOf(JNIEnv* env, jobject thiz) {
  return reinterpret_cast<SurfaceTextureState*>(env->GetLongField(thiz, gST.surface_texture));
}

// SurfaceTexture.nativeInit(isDetached, texName, singleBufferMode, weakSelf).
void JNICALL ST_init(JNIEnv* env, jobject thiz, jboolean detached, jint tex_name,
                     jboolean single_buffer_mode, jobject weak_self) {
  auto* s = new SurfaceTextureState();
  s->surface = android::sp<QueueSurface>::make(1, 1, single_buffer_mode != JNI_FALSE);
  s->consumer = std::make_unique<gesher::media::GlTextureConsumer>(
      detached != JNI_FALSE, static_cast<uint32_t>(tex_name));
  s->weak_self = env->NewGlobalRef(weak_self);
  jobject weak = s->weak_self;
  s->surface->SetListener([weak] {
    JNIEnv* e = Env();
    if (e == nullptr) return;
    e->CallStaticVoidMethod(gST.surface_texture_class, gST.post_event, weak);
    if (e->ExceptionCheck()) e->ExceptionClear();
  });
  env->SetLongField(thiz, gST.surface_texture, reinterpret_cast<jlong>(s));
}

void ReleaseState(JNIEnv* env, SurfaceTextureState* s) {
  if (s == nullptr || s->released) return;
  s->released = true;
  s->surface->Abandon();
  s->consumer->Abandon();
}

void JNICALL ST_release(JNIEnv* env, jobject thiz) { ReleaseState(env, StateOf(env, thiz)); }

void JNICALL ST_finalize(JNIEnv* env, jobject thiz) {
  SurfaceTextureState* s = StateOf(env, thiz);
  if (s == nullptr) return;
  ReleaseState(env, s);
  env->SetLongField(thiz, gST.surface_texture, 0);
  env->DeleteGlobalRef(s->weak_self);
  delete s;
}

jboolean JNICALL ST_isReleased(JNIEnv* env, jobject thiz) {
  SurfaceTextureState* s = StateOf(env, thiz);
  return s == nullptr || s->released ? JNI_TRUE : JNI_FALSE;
}

void JNICALL ST_setDefaultBufferSize(JNIEnv* env, jobject thiz, jint w, jint h) {
  if (SurfaceTextureState* s = StateOf(env, thiz)) s->surface->SetDefaultSize(w, h);
}

// updateTexImage and releaseTexImage throw as android_graphics_SurfaceTexture.cpp
// does: INVALID_OPERATION (no or another EGL context current) is an
// IllegalStateException, other errors (abandoned: NO_INIT) a RuntimeException.
void ThrowForStatus(JNIEnv* env, int err, const char* invalid_operation) {
  if (err == gesher::media::GlTextureConsumer::kInvalidOperation) {
    jniThrowException(env, "java/lang/IllegalStateException", invalid_operation);
  } else if (err < 0) {
    jniThrowException(env, "java/lang/RuntimeException",
                      "Error during updateTexImage (see logcat for details)");
  }
}

// The newest frame into the external texture (surface_texture_gl.h).
void JNICALL ST_updateTexImage(JNIEnv* env, jobject thiz) {
  SurfaceTextureState* s = StateOf(env, thiz);
  if (s == nullptr) return;
  ThrowForStatus(env, s->consumer->UpdateTexImage(s->surface->Latest()),
                 "Unable to update texture contents (see logcat for details)");
}

void JNICALL ST_releaseTexImage(JNIEnv* env, jobject thiz) {
  SurfaceTextureState* s = StateOf(env, thiz);
  if (s == nullptr) return;
  uint64_t released_frame = 0;
  const int status = s->consumer->ReleaseTexImage(&released_frame);
  if (released_frame != 0) s->surface->ReleaseFrame(released_frame);
  ThrowForStatus(env, status, "Unable to release texture contents (see logcat for details)");
}

jlong JNICALL ST_getTimestamp(JNIEnv* env, jobject thiz) {
  SurfaceTextureState* s = StateOf(env, thiz);
  return s != nullptr ? s->consumer->Timestamp() : 0;
}

jint JNICALL ST_getDataSpace(JNIEnv* env, jobject thiz) {
  SurfaceTextureState* s = StateOf(env, thiz);
  return s != nullptr ? s->consumer->Dataspace() : 0;
}

// The latched frame's transform: the identity before one is latched, then the
// vertical flip of a buffer without crop or transform.
void JNICALL ST_getTransformMatrix(JNIEnv* env, jobject thiz, jfloatArray mtx) {
  SurfaceTextureState* s = StateOf(env, thiz);
  float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  if (s != nullptr) s->consumer->TransformMatrix(m);
  if (mtx != nullptr && env->GetArrayLength(mtx) >= 16) env->SetFloatArrayRegion(mtx, 0, 16, m);
}

// The Java side throws RuntimeException for a non-zero status.
jint JNICALL ST_detachFromGLContext(JNIEnv* env, jobject thiz) {
  SurfaceTextureState* s = StateOf(env, thiz);
  return s != nullptr ? s->consumer->DetachFromContext() : 0;
}

jint JNICALL ST_attachToGLContext(JNIEnv* env, jobject thiz, jint tex_name) {
  SurfaceTextureState* s = StateOf(env, thiz);
  return s != nullptr ? s->consumer->AttachToContext(static_cast<uint32_t>(tex_name)) : 0;
}

// Surface.nativeCreateFromSurfaceTexture(SurfaceTexture): its producer side.
jlong JNICALL Surface_createFromSurfaceTexture(JNIEnv* env, jclass, jobject surface_texture) {
  SurfaceTextureState* s = surface_texture != nullptr ? StateOf(env, surface_texture) : nullptr;
  if (s == nullptr || s->released) {
    jniThrowException(env, "java/lang/IllegalArgumentException",
                      "SurfaceTexture has already been released");
    return 0;
  }
  s->surface->incStrong(reinterpret_cast<void*>(&Surface_createFromSurfaceTexture));
  return reinterpret_cast<jlong>(static_cast<android::Surface*>(s->surface.get()));
}

// TextureView.nCreateNativeWindow(SurfaceTexture) / nDestroyNativeWindow(): the window
// TextureView.lockCanvas would draw into (TextureView.mNativeWindow).
jfieldID gTextureViewNativeWindow;

void JNICALL TV_createNativeWindow(JNIEnv* env, jobject thiz, jobject surface_texture) {
  if (gTextureViewNativeWindow == nullptr) {
    jclass c = env->GetObjectClass(thiz);
    gTextureViewNativeWindow = env->GetFieldID(c, "mNativeWindow", "J");
    env->DeleteLocalRef(c);
    if (gTextureViewNativeWindow == nullptr) {
      env->ExceptionClear();
      return;
    }
  }
  SurfaceTextureState* s = surface_texture != nullptr ? StateOf(env, surface_texture) : nullptr;
  if (s == nullptr) return;
  s->surface->incStrong(reinterpret_cast<void*>(&TV_createNativeWindow));
  env->SetLongField(thiz, gTextureViewNativeWindow,
                    reinterpret_cast<jlong>(static_cast<ANativeWindow*>(s->surface.get())));
}

void JNICALL TV_destroyNativeWindow(JNIEnv* env, jobject thiz) {
  if (gTextureViewNativeWindow == nullptr) return;
  auto* w = reinterpret_cast<ANativeWindow*>(env->GetLongField(thiz, gTextureViewNativeWindow));
  env->SetLongField(thiz, gTextureViewNativeWindow, 0);
  if (QueueSurface* q = QueueSurface::From(w)) q->decStrong(reinterpret_cast<void*>(&TV_createNativeWindow));
}

// TextureView.lockCanvas / unlockCanvasAndPost (surfaces track): the Canvas draws into the
// SurfaceTexture's producer (its QueueSurface), as core/jni/android_view_TextureView.cpp
// does on a device; the frame posted becomes the layer's latest one.
jboolean JNICALL TV_lockCanvas(JNIEnv* env, jclass, jlong native_window, jobject canvas_obj,
                               jobject dirty) {
  auto* window = reinterpret_cast<ANativeWindow*>(native_window);
  if (window == nullptr) return JNI_FALSE;
  jclass rect_class = env->FindClass("android/graphics/Rect");
  jfieldID left = env->GetFieldID(rect_class, "left", "I");
  jfieldID top = env->GetFieldID(rect_class, "top", "I");
  jfieldID right = env->GetFieldID(rect_class, "right", "I");
  jfieldID bottom = env->GetFieldID(rect_class, "bottom", "I");
  ARect rect = {0, 0, 0x3FFF, 0x3FFF};
  if (dirty != nullptr) {
    rect = {env->GetIntField(dirty, left), env->GetIntField(dirty, top),
            env->GetIntField(dirty, right), env->GetIntField(dirty, bottom)};
  }
  ANativeWindow_Buffer buffer;
  if (ANativeWindow_lock(window, &buffer, &rect) != 0) {
    env->DeleteLocalRef(rect_class);
    return JNI_FALSE;
  }
  // Within the buffer (libgui's Surface::lock clips the dirty region the same way).
  if (rect.left < 0) rect.left = 0;
  if (rect.top < 0) rect.top = 0;
  if (rect.right > buffer.width) rect.right = buffer.width;
  if (rect.bottom > buffer.height) rect.bottom = buffer.height;
  android::graphics::Canvas canvas(env, canvas_obj);
  canvas.setBuffer(&buffer, ADATASPACE_UNKNOWN);
  canvas.clipRect({rect.left, rect.top, rect.right, rect.bottom});
  if (dirty != nullptr) {
    env->SetIntField(dirty, left, rect.left);
    env->SetIntField(dirty, top, rect.top);
    env->SetIntField(dirty, right, rect.right);
    env->SetIntField(dirty, bottom, rect.bottom);
  }
  env->DeleteLocalRef(rect_class);
  return JNI_TRUE;
}

void JNICALL TV_unlockCanvasAndPost(JNIEnv* env, jclass, jlong native_window, jobject canvas_obj) {
  android::graphics::Canvas canvas(env, canvas_obj);
  canvas.setBuffer(nullptr, ADATASPACE_UNKNOWN);
  if (auto* window = reinterpret_cast<ANativeWindow*>(native_window)) {
    ANativeWindow_unlockAndPost(window);
  }
}

// --- TextureView's layer --------------------------------------------------------------------

SkRect VideoSourceRect(const SurfaceFrame& frame, int width, int height) {
  const auto crop = gesher::media::VideoDisplayCrop(
      frame.width, frame.height, width, height, frame.video_scaling_mode);
  return SkRect::MakeLTRB(crop.left, crop.top, crop.right, crop.bottom);
}

class TextureLayer : public android::VirtualLightRefBase {
 public:
  std::mutex mu;
  android::sp<QueueSurface> surface;
  int width = 0, height = 0;
  bool blend = false;
  SkMatrix transform = SkMatrix::I();
  int alpha = 255;
  SkBlendMode mode = SkBlendMode::kSrcOver;
  sk_sp<SkColorFilter> filter;
  FrameImages images;

  sk_sp<SkImage> Image(std::shared_ptr<const SurfaceFrame>* frame_out = nullptr) {
    // Serialize cache publication with attachment/detachment. Otherwise an
    // older in-flight read could repopulate the cache after detach cleared it.
    std::lock_guard<std::mutex> lock(mu);
    auto frame = surface != nullptr ? surface->Latest() : nullptr;
    if (frame_out != nullptr) *frame_out = frame;
    return images.Get(frame);
  }
};

class TextureLayerDrawable : public SkDrawable {
 public:
  explicit TextureLayerDrawable(TextureLayer* layer) : layer_(layer) {}

 protected:
  SkRect onGetBounds() override {
    std::lock_guard<std::mutex> lock(layer_->mu);
    return SkRect::MakeIWH(layer_->width, layer_->height);
  }

  void onDraw(SkCanvas* canvas) override {
    std::shared_ptr<const SurfaceFrame> frame;
    sk_sp<SkImage> image = layer_->Image(&frame);
    if (image == nullptr) return;
    SkPaint paint;
    SkMatrix m;
    int w, h;
    {
      std::lock_guard<std::mutex> lock(layer_->mu);
      paint.setAlpha(static_cast<U8CPU>(layer_->alpha));
      paint.setBlendMode(layer_->mode);
      paint.setColorFilter(layer_->filter);
      m = layer_->transform;
      w = layer_->width;
      h = layer_->height;
    }
    canvas->save();
    canvas->concat(m);
    canvas->drawImageRect(image.get(), VideoSourceRect(*frame, w, h),
                          SkRect::MakeIWH(w, h), SkSamplingOptions(SkFilterMode::kLinear), &paint,
                          frame->video_scaling_mode == 2 ? SkCanvas::kStrict_SrcRectConstraint
                                                         : SkCanvas::kFast_SrcRectConstraint);
    canvas->restore();
  }

 private:
  android::sp<TextureLayer> layer_;
};

TextureLayer* LayerOf(jlong ptr) { return reinterpret_cast<TextureLayer*>(ptr); }

// SkiaCanvas::drawDrawable is protected: reached through a member pointer taken in a
// derived class (never instantiated).
struct CanvasAccess : android::SkiaCanvas {
  static auto DrawDrawable() { return &CanvasAccess::drawDrawable; }
};

// Both Canvas::create_canvas (software) and hwui's SkiaRecordingCanvas use
// SkiaCanvas. Its underlying SkCanvas draws immediately or records the drawable;
// SurfaceView must support either without changing the Activity's rendering mode.
void RecordDrawable(android::Canvas* canvas, SkDrawable* drawable) {
  auto* skia = static_cast<android::SkiaCanvas*>(canvas);
  (skia->*CanvasAccess::DrawDrawable())(drawable);
}

// HardwareRenderer.nCreateTextureLayer(proxy): TextureLayer's VirtualRefBasePtr takes
// the first reference.
jlong JNICALL HR_createTextureLayer(JNIEnv*, jclass, jlong) {
  return reinterpret_cast<jlong>(new TextureLayer());
}

// A TextureView's frame copied into a Bitmap (TextureView.getBitmap).
jboolean JNICALL HR_copyLayerInto(JNIEnv*, jclass, jlong, jlong layer_ptr, jlong bitmap_ptr) {
  TextureLayer* layer = LayerOf(layer_ptr);
  std::shared_ptr<const SurfaceFrame> frame;
  sk_sp<SkImage> image = layer != nullptr ? layer->Image(&frame) : nullptr;
  if (image == nullptr) return JNI_FALSE;
  int width, height;
  {
    std::lock_guard<std::mutex> lock(layer->mu);
    width = layer->width;
    height = layer->height;
  }
  SkBitmap bitmap;
  android::bitmap::toBitmap(bitmap_ptr).getSkBitmap(&bitmap);
  SkCanvas canvas(bitmap);
  canvas.drawImageRect(image.get(), VideoSourceRect(*frame, width, height),
                       SkRect::MakeIWH(bitmap.width(), bitmap.height()),
                       SkSamplingOptions(SkFilterMode::kLinear), nullptr,
                       SkCanvas::kStrict_SrcRectConstraint);
  bitmap.notifyPixelsChanged();
  return JNI_TRUE;
}

// The drawable reads the latest frame when it plays back: nothing to push.
void JNICALL HR_pushLayerUpdate(JNIEnv*, jclass, jlong, jlong) {}
void JNICALL HR_cancelLayerUpdate(JNIEnv*, jclass, jlong, jlong) {}

void JNICALL HR_detachSurfaceTexture(JNIEnv*, jclass, jlong, jlong layer_ptr) {
  if (TextureLayer* layer = LayerOf(layer_ptr)) {
    std::lock_guard<std::mutex> lock(layer->mu);
    layer->surface = nullptr;
    layer->images.Get(nullptr);
  }
}

jboolean JNICALL TL_prepare(JNIEnv*, jclass, jlong ptr, jint width, jint height, jboolean opaque) {
  TextureLayer* layer = LayerOf(ptr);
  if (layer == nullptr) return JNI_FALSE;
  std::lock_guard<std::mutex> lock(layer->mu);
  bool changed = layer->width != width || layer->height != height || layer->blend == (opaque != 0);
  layer->width = width;
  layer->height = height;
  layer->blend = !opaque;
  return changed ? JNI_TRUE : JNI_FALSE;
}

void JNICALL TL_setLayerPaint(JNIEnv*, jclass, jlong ptr, jlong paint_ptr) {
  TextureLayer* layer = LayerOf(ptr);
  if (layer == nullptr) return;
  auto* paint = reinterpret_cast<android::Paint*>(paint_ptr);
  std::lock_guard<std::mutex> lock(layer->mu);
  if (paint == nullptr) {
    layer->alpha = 255;
    layer->mode = SkBlendMode::kSrcOver;
    layer->filter = nullptr;
  } else {
    layer->alpha = paint->getAlpha();
    layer->mode = paint->asBlendMode().value_or(SkBlendMode::kSrcOver);
    layer->filter = paint->refColorFilter();
  }
}

void JNICALL TL_setTransform(JNIEnv*, jclass, jlong ptr, jlong matrix_ptr) {
  TextureLayer* layer = LayerOf(ptr);
  if (layer == nullptr) return;
  auto* m = reinterpret_cast<SkMatrix*>(matrix_ptr);
  std::lock_guard<std::mutex> lock(layer->mu);
  layer->transform = m != nullptr ? *m : SkMatrix::I();
}

void JNICALL TL_setSurfaceTexture(JNIEnv* env, jclass, jlong ptr, jobject surface_texture) {
  TextureLayer* layer = LayerOf(ptr);
  SurfaceTextureState* s = surface_texture != nullptr ? StateOf(env, surface_texture) : nullptr;
  if (layer == nullptr) return;
  std::lock_guard<std::mutex> lock(layer->mu);
  android::sp<QueueSurface> next = s != nullptr ? s->surface : nullptr;
  if (layer->surface != next) {
    layer->surface = std::move(next);
    layer->images.Get(nullptr);
  }
}

void JNICALL TL_updateSurfaceTexture(JNIEnv*, jclass, jlong) {}

// RecordingCanvas.nDrawTextureLayer(canvas, layer), a @CriticalNative.
void JNICALL RC_drawTextureLayer(jlong canvas_ptr, jlong layer_ptr) {
  auto* canvas = reinterpret_cast<android::Canvas*>(canvas_ptr);
  TextureLayer* layer = LayerOf(layer_ptr);
  if (canvas == nullptr || layer == nullptr) return;
  sk_sp<SkDrawable> drawable(new TextureLayerDrawable(layer));
  RecordDrawable(canvas, drawable.get());
}

// --- SurfaceView ----------------------------------------------------------------------------

struct ViewSurface {
  std::shared_ptr<gesher::hwui::SurfaceRefresh> refresh = std::make_shared<gesher::hwui::SurfaceRefresh>();
  android::sp<QueueSurface> surface;
  jweak view = nullptr;  // the SurfaceView, invalidated by each frame
  FrameImages images;
  // Surfaces track: an invalidation is on its way (cleared when the view records its
  // frame), so a fast producer (EGL at 60 Hz) does not flood the UI thread with them.
  FrameInvalidation invalidation;
  std::atomic<unsigned> requests{0}, failures{0}, draws{0}, consumes{0};
  std::atomic<bool> traced_nonblack{false};
  std::atomic<bool> pending_frame{false};
  std::atomic<uint64_t> traced_frame{0};  // GESHER_PERF_TRACE: the last frame drawn
};

bool TraceInvalidation() {
  static const bool enabled = std::getenv("GESHER_SURFACE_TRACE_INVALIDATION") != nullptr;
  return enabled;
}

const char* InvalidationResult(FrameInvalidation::Result result) {
  switch (result) {
    case FrameInvalidation::Result::kPosted: return "posted";
    case FrameInvalidation::Result::kCoalesced: return "coalesced";
    case FrameInvalidation::Result::kNoEnv: return "no-env";
    case FrameInvalidation::Result::kNoView: return "no-view";
    case FrameInvalidation::Result::kJavaFailure: return "java-failure";
  }
  return "unknown";
}

void TraceRequest(ViewSurface* vs, FrameInvalidation::Result result) {
  if (!TraceInvalidation()) return;
  const unsigned request = vs->requests.fetch_add(1, std::memory_order_relaxed) + 1;
  const bool failed = result != FrameInvalidation::Result::kPosted &&
                      result != FrameInvalidation::Result::kCoalesced;
  const unsigned failure = failed ? vs->failures.fetch_add(1, std::memory_order_relaxed) + 1 : 0;
  const auto frame = vs->surface->Latest();
  size_t nonblack = 0;
  bool first_nonblack = false;
  const bool sampled = frame != nullptr && (request <= 8 ||
      (request <= 64 && !vs->traced_nonblack.load(std::memory_order_relaxed)));
  if (sampled) {
    for (uint32_t pixel : frame->pixels) nonblack += (pixel & 0xffffffu) != 0;
    if (nonblack != 0) first_nonblack = !vs->traced_nonblack.exchange(true, std::memory_order_relaxed);
  }
  if (request <= 8 || (failed && failure <= 16) || first_nonblack) {
    std::fprintf(stderr, "GesherSurface invalidation: surface %p request %u latest-frame %llu %s; "
                         "size %dx%d sampled %d nonblack %zu first-nonblack %d failures %u\n",
                 static_cast<void*>(vs), request,
                 static_cast<unsigned long long>(frame != nullptr ? frame->number : 0),
                 InvalidationResult(result), frame != nullptr ? frame->width : 0,
                 frame != nullptr ? frame->height : 0, sampled, nonblack, first_nonblack,
                 vs->failures.load(std::memory_order_relaxed));
  }
}

std::mutex gViewMutex;
std::map<jlong, std::shared_ptr<ViewSurface>> gViewSurfaces;  // by BLASTBufferQueue handle
// Buffer sizes BLASTBufferQueue.update gave before the surface was made.
std::map<jlong, std::pair<int, int>> gPendingSize;
jfieldID gSurfaceNativeObject;  // Surface.mNativeObject

std::shared_ptr<ViewSurface> ViewSurfaceFor(jlong blast, bool create) {
  std::lock_guard<std::mutex> lock(gViewMutex);
  auto it = gViewSurfaces.find(blast);
  if (it != gViewSurfaces.end()) return it->second;
  if (!create) return nullptr;
  auto vs = std::make_shared<ViewSurface>();
  vs->surface = android::sp<QueueSurface>::make(1, 1);
  // A SurfaceView's layer is composited into its window (Android's SurfaceFlinger
  // does that for its BLAST surface), so hwui paces its frames like a window's.
  vs->surface->SetQueuesToWindowComposer(true);
  std::weak_ptr<ViewSurface> weak = vs;
  vs->surface->SetListener([weak] {
    std::shared_ptr<ViewSurface> v = weak.lock();
    if (v == nullptr) return;
    // The committed display list can sample the latest frame even while
    // the UI thread is busy. Keep normal invalidation for layout and fallback.
    v->refresh->Request();
    const auto result = v->invalidation.Request([&] {
      JNIEnv* env = Env();
      if (env == nullptr) return FrameInvalidation::Result::kNoEnv;
      jobject view;
      {
        std::lock_guard<std::mutex> lock(gViewMutex);
        view = v->view != nullptr ? env->NewLocalRef(v->view) : nullptr;
      }
      if (view == nullptr) {
        if (env->ExceptionCheck()) {
          env->ExceptionClear();
          return FrameInvalidation::Result::kJavaFailure;
        }
        v->pending_frame.store(true, std::memory_order_release);
        return FrameInvalidation::Result::kNoView;
      }
      env->CallVoidMethod(view, gST.post_invalidate);
      const bool posted = !env->ExceptionCheck();
      if (!posted) env->ExceptionClear();
      env->DeleteLocalRef(view);
      return posted ? FrameInvalidation::Result::kPosted : FrameInvalidation::Result::kJavaFailure;
    });
    TraceRequest(v.get(), result);
  });
  gViewSurfaces[blast] = vs;
  return vs;
}

class ViewSurfaceDrawable : public SkDrawable {
 public:
  ViewSurfaceDrawable(std::shared_ptr<ViewSurface> vs, int w, int h, float radius, float alpha)
      : vs_(std::move(vs)), w_(w), h_(h), radius_(radius), alpha_(alpha) {}

 protected:
  SkRect onGetBounds() override { return SkRect::MakeIWH(w_, h_); }

  void onDraw(SkCanvas* canvas) override {
    // Each frame of the SurfaceView drawn into its window; the count is the
    // frames its producer queued since the last one drawn that were never shown.
    static gesher::perf::Site draw_site("SurfaceView: draw its frame into the window (count: frames not shown)");
    const int64_t draw_start = gesher::perf::Now();
    const auto frame = vs_->surface->Latest();
    vs_->refresh->BindCurrent();
    sk_sp<SkImage> image = vs_->images.Get(frame);
    if (TraceInvalidation()) {
      const unsigned consume = vs_->consumes.fetch_add(1, std::memory_order_relaxed) + 1;
      if (consume <= 16) {
        std::fprintf(stderr, "GesherSurface invalidation: surface %p consume %u frame %llu "
                             "image %d view %dx%d\n", static_cast<void*>(vs_.get()), consume,
                     static_cast<unsigned long long>(frame != nullptr ? frame->number : 0),
                     image != nullptr, w_, h_);
      }
    }
    if (image == nullptr) return;
    SkPaint paint;
    paint.setAlphaf(alpha_);
    canvas->save();
    if (radius_ > 0) {
      canvas->clipRRect(SkRRect::MakeRectXY(SkRect::MakeIWH(w_, h_), radius_, radius_), true);
    }
    // The buffer scaled to the view, as SurfaceFlinger scales a SurfaceView's layer.
    canvas->drawImageRect(image.get(), VideoSourceRect(*frame, w_, h_),
                          SkRect::MakeIWH(w_, h_), SkSamplingOptions(SkFilterMode::kLinear), &paint,
                          frame->video_scaling_mode == 2 ? SkCanvas::kStrict_SrcRectConstraint
                                                         : SkCanvas::kFast_SrcRectConstraint);
    canvas->restore();
    if (gesher::perf::Enabled()) {
      const uint64_t last = vs_->traced_frame.exchange(frame->number, std::memory_order_relaxed);
      if (last != frame->number) {
        draw_site.Add(gesher::perf::Now() - draw_start,
                      last != 0 && frame->number > last + 1 ? static_cast<int64_t>(frame->number - last - 1) : 0);
      }
    }
  }

 private:
  std::shared_ptr<ViewSurface> vs_;
  int w_, h_;
  float radius_, alpha_;
};

// SurfaceView.nativeGesherDrawSurface(canvas, blast, view, width, height, radius, alpha)
// (frameworks/base patch 0300): the surface's latest frame where the SurfaceView is.
void JNICALL SV_drawSurface(JNIEnv* env, jclass, jlong canvas_ptr, jlong blast, jobject view,
                            jint width, jint height, jfloat radius, jfloat alpha) {
  auto* canvas = reinterpret_cast<android::Canvas*>(canvas_ptr);
  std::shared_ptr<ViewSurface> vs = ViewSurfaceFor(blast, true);
  if (canvas == nullptr || vs == nullptr) return;
  bool was_unbound = false;
  vs->invalidation.Acknowledge([&] {
    std::lock_guard<std::mutex> lock(gViewMutex);
    if (vs->view == nullptr || !env->IsSameObject(vs->view, view)) {
      if (vs->view != nullptr) env->DeleteWeakGlobalRef(vs->view);
      vs->view = env->NewWeakGlobalRef(view);
      was_unbound = true;
    }
  });
  if (env->ExceptionCheck()) return;
  if (was_unbound && (vs->pending_frame.exchange(false, std::memory_order_acq_rel) ||
                      (vs->surface != nullptr && vs->surface->frames() > 0))) {
    env->CallVoidMethod(view, gST.post_invalidate);
    if (env->ExceptionCheck()) env->ExceptionClear();
  }
  if (TraceInvalidation()) {
    const unsigned draw = vs->draws.fetch_add(1, std::memory_order_relaxed) + 1;
    if (draw <= 16) {
      std::fprintf(stderr, "GesherSurface invalidation: surface %p draw %u binding-before-ack "
                           "frame %llu view %dx%d\n", static_cast<void*>(vs.get()), draw,
                   static_cast<unsigned long long>(vs->surface->frames()), width, height);
    }
  }
  sk_sp<SkDrawable> drawable(new ViewSurfaceDrawable(vs, width, height, radius, alpha));
  RecordDrawable(canvas, drawable.get());
}

// BLASTBufferQueue.nativeUpdate: the stand-in's tagging (a window's adapter), and a
// SurfaceView's buffer size.
void JNICALL BBQ_update(JNIEnv* env, jobject thiz, jlong ptr, jlong surface_control, jlong width,
                        jlong height, jint format) {
  gesher_device_Blast_update(env, thiz, ptr, surface_control, width, height, format);
  if (std::shared_ptr<ViewSurface> vs = ViewSurfaceFor(ptr, false)) {
    vs->surface->SetDefaultSize(static_cast<int>(width), static_cast<int>(height));
  }
  {
    std::lock_guard<std::mutex> lock(gViewMutex);
    auto it = gViewSurfaces.find(ptr);
    if (it == gViewSurfaces.end()) {
      // Remember the size for the surface made later (nativeGetFromBlastBufferQueue).
      gPendingSize[ptr] = {static_cast<int>(width), static_cast<int>(height)};
    }
  }
}

void JNICALL BBQ_destroy(JNIEnv* env, jclass, jlong ptr) {
  std::shared_ptr<ViewSurface> vs;
  {
    std::lock_guard<std::mutex> lock(gViewMutex);
    auto it = gViewSurfaces.find(ptr);
    if (it != gViewSurfaces.end()) {
      vs = it->second;
      vs->refresh->Detach();
      gViewSurfaces.erase(it);
    }
    gPendingSize.erase(ptr);
    if (vs != nullptr && vs->view != nullptr) {
      env->DeleteWeakGlobalRef(vs->view);
      vs->view = nullptr;
    }
  }
}

android::sp<QueueSurface> SurfaceForBlast(jlong blast) {
  std::shared_ptr<ViewSurface> vs = ViewSurfaceFor(blast, true);
  std::lock_guard<std::mutex> lock(gViewMutex);
  auto it = gPendingSize.find(blast);
  if (it != gPendingSize.end()) {
    vs->surface->SetDefaultSize(it->second.first, it->second.second);
    gPendingSize.erase(it);
  }
  return vs->surface;
}

// BLASTBufferQueue.nativeGetSurface: a window's adapter gives the window's Surface (the
// stand-in's provider); any other (a SurfaceView's) its QueueSurface.
jobject JNICALL BBQ_getSurface(JNIEnv* env, jclass clazz, jlong ptr, jboolean handle) {
  jobject s = gesher_device_Blast_getSurface(env, clazz, ptr, handle);
  if (s != nullptr) return s;
  android::sp<android::Surface> surface = SurfaceForBlast(ptr);
  return android::android_view_Surface_createFromSurface(env, surface);
}

// Surface.nativeGetFromBlastBufferQueue(nativeObject, blast).
jlong JNICALL Surface_getFromBlastBufferQueue(JNIEnv* env, jclass, jlong native_object, jlong blast) {
  // A window's adapter: the window's Surface (from the stand-ins' provider).
  jobject window_surface = gesher_device_Blast_getSurface(env, nullptr, blast, JNI_FALSE);
  if (window_surface != nullptr) {
    jlong p = env->GetLongField(window_surface, gSurfaceNativeObject);
    env->DeleteLocalRef(window_surface);
    if (p == native_object || p == 0) return p;
    reinterpret_cast<android::Surface*>(p)->incStrong(reinterpret_cast<void*>(&Surface_getFromBlastBufferQueue));
    return p;
  }
  android::sp<QueueSurface> surface = SurfaceForBlast(blast);
  auto* raw = static_cast<android::Surface*>(surface.get());
  if (reinterpret_cast<jlong>(raw) == native_object) return native_object;
  raw->incStrong(reinterpret_cast<void*>(&Surface_getFromBlastBufferQueue));
  return reinterpret_cast<jlong>(raw);
}

void Register(JNIEnv* env, const char* class_name, const JNINativeMethod* methods, int count) {
  jclass c = env->FindClass(class_name);
  if (c == nullptr) {
    env->ExceptionClear();
    ALOGI("gesher-media: %s not on the class path; its surface natives skipped", class_name);
    return;
  }
  for (int i = 0; i < count; i++) {
    if (env->RegisterNatives(c, &methods[i], 1) != 0) {
      env->ExceptionClear();
      ALOGW("gesher-media: %s.%s%s not registered", class_name, methods[i].name, methods[i].signature);
    }
  }
  env->DeleteLocalRef(c);
}

#define N(fn) reinterpret_cast<void*>(&(fn))

const JNINativeMethod kSurfaceTexture[] = {
    {"nativeInit", "(ZIZLjava/lang/ref/WeakReference;)V", N(ST_init)},
    {"nativeFinalize", "()V", N(ST_finalize)},
    {"nativeGetTransformMatrix", "([F)V", N(ST_getTransformMatrix)},
    {"nativeGetTimestamp", "()J", N(ST_getTimestamp)},
    {"nativeGetDataSpace", "()I", N(ST_getDataSpace)},
    {"nativeSetDefaultBufferSize", "(II)V", N(ST_setDefaultBufferSize)},
    {"nativeUpdateTexImage", "()V", N(ST_updateTexImage)},
    {"nativeReleaseTexImage", "()V", N(ST_releaseTexImage)},
    {"nativeDetachFromGLContext", "()I", N(ST_detachFromGLContext)},
    {"nativeAttachToGLContext", "(I)I", N(ST_attachToGLContext)},
    {"nativeRelease", "()V", N(ST_release)},
    {"nativeIsReleased", "()Z", N(ST_isReleased)},
};

const JNINativeMethod kSurface[] = {
    {"nativeCreateFromSurfaceTexture", "(Landroid/graphics/SurfaceTexture;)J",
     N(Surface_createFromSurfaceTexture)},
    {"nativeGetFromBlastBufferQueue", "(JJ)J", N(Surface_getFromBlastBufferQueue)},
};

const JNINativeMethod kHardwareRenderer[] = {
    {"nCreateTextureLayer", "(J)J", N(HR_createTextureLayer)},
    {"nCopyLayerInto", "(JJJ)Z", N(HR_copyLayerInto)},
    {"nPushLayerUpdate", "(JJ)V", N(HR_pushLayerUpdate)},
    {"nCancelLayerUpdate", "(JJ)V", N(HR_cancelLayerUpdate)},
    {"nDetachSurfaceTexture", "(JJ)V", N(HR_detachSurfaceTexture)},
};

const JNINativeMethod kTextureLayer[] = {
    {"nPrepare", "(JIIZ)Z", N(TL_prepare)},
    {"nSetLayerPaint", "(JJ)V", N(TL_setLayerPaint)},
    {"nSetTransform", "(JJ)V", N(TL_setTransform)},
    {"nSetSurfaceTexture", "(JLandroid/graphics/SurfaceTexture;)V", N(TL_setSurfaceTexture)},
    {"nUpdateSurfaceTexture", "(J)V", N(TL_updateSurfaceTexture)},
};

const JNINativeMethod kRecordingCanvas[] = {
    {"nDrawTextureLayer", "(JJ)V", N(RC_drawTextureLayer)},
};

const JNINativeMethod kBlast[] = {
    {"nativeUpdate", "(JJJJI)V", N(BBQ_update)},
    {"nativeGetSurface", "(JZ)Landroid/view/Surface;", N(BBQ_getSurface)},
    {"nativeDestroy", "(J)V", N(BBQ_destroy)},
};

const JNINativeMethod kTextureView[] = {
    {"nCreateNativeWindow", "(Landroid/graphics/SurfaceTexture;)V", N(TV_createNativeWindow)},
    {"nDestroyNativeWindow", "()V", N(TV_destroyNativeWindow)},
    {"nLockCanvas", "(JLandroid/graphics/Canvas;Landroid/graphics/Rect;)Z", N(TV_lockCanvas)},
    {"nUnlockCanvasAndPost", "(JLandroid/graphics/Canvas;)V", N(TV_unlockCanvasAndPost)},
};

const JNINativeMethod kSurfaceView[] = {
    {"nativeGesherDrawSurface", "(JJLandroid/view/SurfaceView;IIFF)V", N(SV_drawSurface)},
};

}  // namespace

// Called by register_gesher_media (compat/media/jni/audio_system_jni.cc).
int register_gesher_media_surfaces(JNIEnv* env) {
  env->GetJavaVM(&gVm);
  jclass st = env->FindClass("android/graphics/SurfaceTexture");
  if (st != nullptr) {
    gST.surface_texture_class = static_cast<jclass>(env->NewGlobalRef(st));
    gST.surface_texture = env->GetFieldID(st, "mSurfaceTexture", "J");
    gST.post_event = env->GetStaticMethodID(st, "postEventFromNative", "(Ljava/lang/ref/WeakReference;)V");
    env->DeleteLocalRef(st);
  }
  jclass surface_class = env->FindClass("android/view/Surface");
  if (surface_class != nullptr) {
    gSurfaceNativeObject = env->GetFieldID(surface_class, "mNativeObject", "J");
    env->DeleteLocalRef(surface_class);
  }
  jclass view = env->FindClass("android/view/View");
  if (view != nullptr) {
    gST.post_invalidate = env->GetMethodID(view, "postInvalidate", "()V");
    env->DeleteLocalRef(view);
  }
  if (env->ExceptionCheck()) env->ExceptionClear();
#define REG(cls, table) Register(env, cls, table, sizeof(table) / sizeof(table[0]))
  REG("android/graphics/SurfaceTexture", kSurfaceTexture);
  REG("android/view/Surface", kSurface);
  REG("android/graphics/HardwareRenderer", kHardwareRenderer);
  REG("android/graphics/TextureLayer", kTextureLayer);
  REG("android/graphics/RecordingCanvas", kRecordingCanvas);
  REG("android/graphics/BLASTBufferQueue", kBlast);
  REG("android/view/SurfaceView", kSurfaceView);
  REG("android/view/TextureView", kTextureView);
#undef REG
  return 0;
}

// --- Surfaces in Parcels (compat/framework/surface_parcel.cc) -------------------------
//
// android.view.Surface crosses processes as a producer endpoint (Chromium's GPU
// process draws into the browser's SurfaceView). surface_parcel.cc, which has
// libbinder, does the Binder side through these (surface_parcel_bridge.h).

namespace {

QueueSurface* QueueOf(jlong native_object) {
  auto* surface = reinterpret_cast<android::Surface*>(native_object);
  return surface != nullptr ? QueueSurface::From(surface) : nullptr;
}

}  // namespace

extern "C" bool gesher_surface_queue_size(jlong native_object, int* width, int* height) {
  QueueSurface* queue = QueueOf(native_object);
  if (queue == nullptr) return false;
  // The consumer's size (BufferQueue's default size), not a producer's user
  // dimensions: NATIVE_WINDOW_WIDTH, as libgui's Surface asks its BufferQueue.
  queue->query(NATIVE_WINDOW_WIDTH, width);
  queue->query(NATIVE_WINDOW_HEIGHT, height);
  return true;
}

extern "C" int gesher_surface_post(jlong native_object, int width, int height, int stride,
                                    int64_t timestamp_ns, const uint32_t* pixels,
                                    int video_scaling_mode, int32_t dataspace) {
  QueueSurface* queue = QueueOf(native_object);
  if (queue == nullptr) return -ENODEV;
  return queue->PostFrame(width, height, stride, pixels, timestamp_ns, video_scaling_mode,
                          dataspace);
}

extern "C" jlong gesher_surface_create_forwarding(int width, int height,
                                                  GesherSurfaceFrameFn on_frame,
                                                  GesherSurfaceReleaseFn release, void* context) {
  android::sp<QueueSurface> surface = android::sp<QueueSurface>::make(width, height);
  // Its NATIVE_WINDOW_QUEUES_TO_WINDOW_COMPOSER stays 0, even when the consumer's
  // surface is a SurfaceView's (1 there): the parcel carries no such flag, and the
  // producer's process only ever sees frames it forwards. The effect: hwui in the
  // producer does not pace frames posted to it by vsync (patch 0787), and the
  // consumer paces what it shows.
  QueueSurface* raw = surface.get();
  const jlong self = reinterpret_cast<jlong>(static_cast<android::Surface*>(raw));
  // The listener owns the context: Publish calls a copy of it, so the context
  // stays while a frame is being handed over, and goes with the last copy once
  // the surface is destroyed or abandoned (which drops its listener).
  std::shared_ptr<void> owner(context, release);
  surface->SetForwardingListener([self, on_frame, owner](const SurfaceFrame& frame) {
    return on_frame(owner.get(), self, frame.width, frame.height, frame.timestamp_ns,
                    frame.pixels.data(), frame.video_scaling_mode, frame.dataspace);
  });
  raw->incStrong(reinterpret_cast<void*>(&gesher_surface_create_forwarding));
  return self;
}

extern "C" void gesher_surface_set_default_size(jlong native_object, int width, int height) {
  if (QueueSurface* queue = QueueOf(native_object)) queue->SetDefaultSize(width, height);
}

extern "C" void gesher_surface_abandon(jlong native_object) {
  if (QueueSurface* queue = QueueOf(native_object)) queue->Abandon();
}

extern "C" android::RefBase* gesher_surface_refbase(jlong native_object) {
  return static_cast<android::RefBase*>(reinterpret_cast<android::Surface*>(native_object));
}
