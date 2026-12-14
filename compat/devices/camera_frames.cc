// Gesher (devices track): where camera frames go (docs/devices.md).
//
// - android.media.ImageReader and its SurfaceImage: Gesher's own natives (the
//   framework's need libgui's BufferItemConsumer). A reader is a queue of
//   images in process memory. RGBA and PRIVATE readers also expose a native QueueSurface
//   so Canvas, NDK and EGL producers can publish images, including Flutter's
//   platform-view render targets. CameraFrames retains its direct YUV/JPEG path.
// - android.hardware.camera2.utils.SurfaceUtils: a reader's size and format,
//   or a window surface's through its ANativeWindow.
// - com.gesher.server.CameraFrames (gesher-app.jar): the camera service hands
//   each frame (NV12) to a target Surface: converted for an ImageReader
//   (YUV_420_888 as I420, RGBA_8888 and PRIVATE as RGBA, JPEG bytes the service
//   encoded), or drawn
//   into a surface that has a native window (ANativeWindow_lock).

#include <dlfcn.h>
#include <gesher/builtin_library.h>
#include <jni.h>
#include <nativehelper/JNIHelp.h>
#include <nativehelper/scoped_local_ref.h>
#include <utils/Errors.h>

#include <stdint.h>
#include <string.h>

#include <algorithm>
#include <deque>
#include <mutex>
#include <memory>
#include <vector>

#include "core_jni_helpers.h"
#include "gesher_jni.h"
#include "camera_frames.h"
#include "camera_trace.h"
#include "../media/ndk/image_reader.h"
#include "../media/surface/reader_surface.h"
#include <gesher/rgba_buffers.h>
#include "../media/video/video_decoder.h"

// libandroid_runtime's host ANativeWindow_fromSurface and the ANativeWindow
// functions dalvikvm defines (docs/graphics.md, docs/native-libs.md).
struct ANativeWindow;
struct ARect {
  int32_t left, top, right, bottom;
};
struct ANativeWindow_Buffer {
  int32_t width, height, stride, format;
  void* bits;
  uint32_t reserved[6];
};
extern "C" {
ANativeWindow* ANativeWindow_fromSurface(JNIEnv* env, jobject surface);
void ANativeWindow_release(ANativeWindow* window);
int32_t ANativeWindow_getWidth(ANativeWindow* window);
int32_t ANativeWindow_getHeight(ANativeWindow* window);
int32_t ANativeWindow_getFormat(ANativeWindow* window);
int32_t ANativeWindow_setBuffersGeometry(ANativeWindow* window, int32_t w, int32_t h,
                                         int32_t format);
int32_t ANativeWindow_lock(ANativeWindow* window, ANativeWindow_Buffer* buffer, ARect* bounds);
int32_t ANativeWindow_unlockAndPost(ANativeWindow* window);
}

namespace android {

namespace {

// HAL formats (system/graphics.h): BLOB is JPEG; YCbCr_420_888 (0x23) is stored
// as I420. RGBA_8888 and IMPLEMENTATION_DEFINED (0x22, PRIVATE: a GPU-sampled
// reader, whose images are sampled as RGBA and have no CPU planes) are stored
// as RGBA, whatever produced the frame (a Canvas/EGL producer through the
// reader's Surface, the camera, or a video decoder, which renders to the
// reader's native window and so arrives as a Surface frame too).
constexpr int kHalRgba8888 = 1;
constexpr int kHalBlob = 0x21;
constexpr int kHalPrivate = 0x22;          // IMPLEMENTATION_DEFINED, ImageFormat.PRIVATE
constexpr int kBadValue = -22;             // -EINVAL, as SurfaceUtils' BAD_VALUE
// GRALLOC_USAGE_SW_READ_OFTEN | HW_TEXTURE (what a preview consumer has).
constexpr int64_t kUsagePreview = 0x100 | 0x3;

struct Plane {
  size_t offset, size;
  int rowStride, pixelStride;
};

// An image's pixels: RGBA ones (an RGBA reader's, a PRIVATE reader's and everything
// drawn into either's Surface) live in a pooled AHardwareBuffer the image holds a
// reference to; YUV and JPEG ones in `data`.
struct Image {
  std::vector<uint8_t> data;
  void* rgba = nullptr;  // the pooled buffer (a reference), instead of `data`
  std::vector<Plane> planes;
  int width = 0, height = 0;
  int64_t timestampNs = 0;
  int dataSpace = 0;
  int halFormat = 0;
  Image() = default;
  Image(const Image&) = delete;
  Image& operator=(const Image&) = delete;
  ~Image() {
    if (rgba != nullptr) gesher::bionic::ahb::ReleaseRgbaBuffer(rgba);
  }
  uint8_t* bytes() { return rgba != nullptr ? gesher::bionic::ahb::RgbaBufferPixels(rgba) : data.data(); }
};

struct Reader {
  jobject weakSelf = nullptr;  // global ref to the WeakReference ImageReader gave
  jobject surface = nullptr;   // global ref to its Surface
  int width = 0, height = 0, maxImages = 1, halFormat = 0, dataSpace = 0;
  int64_t usage = 0;
  std::mutex mutex;
  std::deque<Image*> pending;
  int acquired = 0;
  bool closed = false;
  std::shared_ptr<gesher::media::ReaderSurface> producer;
  // RGBA buffers frames are written into (a reference each, the pool's own),
  // least recently used first. A frame goes into the first one that only
  // EGLImages (and the pool) still reference, which moves to the back: the one
  // released longest ago is rewritten, so the pool's slack separates a rewrite
  // from the buffer's last use, and the buffers, with their ids, repeat. A pool
  // whose buffers are all held by Images grows, and its front entries are let
  // go past twice maxImages (the queue and the acquired images) + 2.
  std::vector<void*> pool;
  // Frames can be sampled by the GPU (GPU_SAMPLED_IMAGE usage or a PRIVATE
  // reader): only then are buffers given a GPU form (ANGLE and the GPU thread).
  bool GpuForm() const { return (usage & 0x100) != 0 || halFormat == kHalPrivate; }
};

// A pooled buffer for the next RGBA frame of `r`, with a reference for the
// caller (an Image); null once the reader is closed, or when memory runs out
// (the caller then keeps the frame in process memory). A new buffer is made
// outside the reader's lock: the first one may start the GPU thread.
void* AcquireRgbaBuffer(const std::shared_ptr<Reader>& r) {
  using namespace gesher::bionic::ahb;
  {
    std::lock_guard<std::mutex> lock(r->mutex);
    if (r->closed) return nullptr;
    for (auto it = r->pool.begin(); it != r->pool.end(); ++it) {
      void* candidate = *it;
      if (RgbaBufferReusable(candidate)) {
        std::rotate(it, it + 1, r->pool.end());  // now the most recently used
        RetainRgbaBuffer(candidate);
        return candidate;
      }
    }
  }
  void* fresh = AllocateRgbaBuffer(r->width, r->height, r->GpuForm());
  if (fresh == nullptr) return nullptr;
  std::lock_guard<std::mutex> lock(r->mutex);
  if (r->closed) {
    ReleaseRgbaBuffer(fresh);
    return nullptr;
  }
  r->pool.push_back(fresh);
  while (static_cast<int>(r->pool.size()) > 2 * r->maxImages + 2) {
    ReleaseRgbaBuffer(r->pool.front());  // its holders keep it alive
    r->pool.erase(r->pool.begin());
  }
  RetainRgbaBuffer(fresh);
  return fresh;
}

// Where an RGBA frame of `r` goes: a pooled buffer, else process memory.
uint8_t* RgbaStorage(const std::shared_ptr<Reader>& r, Image* image) {
  image->rgba = AcquireRgbaBuffer(r);
  if (image->rgba != nullptr) return image->bytes();
  image->data.resize(static_cast<size_t>(r->width) * r->height * 4);
  return image->data.data();
}

struct {
  JavaVM* vm;
  jclass readerClass;
  jfieldID readerContext;
  jmethodID postEvent;
  jfieldID imageBuffer, imageTimestamp, imageDataSpace, imageTransform, imageScalingMode;
  jclass planeClass;
  jmethodID planeCtor;
  jclass surfaceClass;
  jmethodID surfaceCtor;
} gIr;

std::mutex gReadersMutex;
std::vector<std::shared_ptr<Reader>> gReaders;

// The reader whose Surface `surface` is, or null.
std::shared_ptr<Reader> ReaderForSurface(JNIEnv* env, jobject surface) {
  if (surface == nullptr) return nullptr;
  std::lock_guard<std::mutex> lock(gReadersMutex);
  for (auto& r : gReaders) {
    if (r->surface != nullptr && env->IsSameObject(r->surface, surface)) return r;
  }
  return nullptr;
}

std::shared_ptr<Reader> ReaderOf(JNIEnv* env, jobject thiz) {
  auto* holder = reinterpret_cast<std::shared_ptr<Reader>*>(env->GetLongField(thiz, gIr.readerContext));
  return holder != nullptr ? *holder : nullptr;
}

void ImageReader_classInit(JNIEnv* env, jclass clazz) {
  env->GetJavaVM(&gIr.vm);
  gIr.readerClass = MakeGlobalRefOrDie(env, clazz);
  gIr.readerContext = GetFieldIDOrDie(env, clazz, "mNativeContext", "J");
  gIr.postEvent = GetStaticMethodIDOrDie(env, clazz, "postEventFromNative",
                                         "(Ljava/lang/Object;)V");
  jclass image = FindClassOrDie(env, "android/media/ImageReader$SurfaceImage");
  gIr.imageBuffer = GetFieldIDOrDie(env, image, "mNativeBuffer", "J");
  gIr.imageTimestamp = GetFieldIDOrDie(env, image, "mTimestamp", "J");
  gIr.imageDataSpace = GetFieldIDOrDie(env, image, "mDataSpace", "I");
  gIr.imageTransform = GetFieldIDOrDie(env, image, "mTransform", "I");
  gIr.imageScalingMode = GetFieldIDOrDie(env, image, "mScalingMode", "I");
  gIr.planeClass = MakeGlobalRefOrDie(
      env, FindClassOrDie(env, "android/media/ImageReader$SurfaceImage$SurfacePlane"));
  gIr.planeCtor = GetMethodIDOrDie(env, gIr.planeClass, "<init>",
                                   "(Landroid/media/ImageReader$SurfaceImage;IILjava/nio/ByteBuffer;)V");
  gIr.surfaceClass = MakeGlobalRefOrDie(env, FindClassOrDie(env, "android/view/Surface"));
  gIr.surfaceCtor = GetMethodIDOrDie(env, gIr.surfaceClass, "<init>", "()V");
}

int EnqueueImage(JNIEnv* env, const std::shared_ptr<Reader>& r, Image* image) {
  jobject weak;
  {
    std::lock_guard<std::mutex> lock(r->mutex);
    if (r->closed) { delete image; return NO_INIT; }
    while (static_cast<int>(r->pending.size()) >= r->maxImages) {
      delete r->pending.front();
      r->pending.pop_front();
    }
    r->pending.push_back(image);
    weak = env->NewLocalRef(r->weakSelf);
  }
  env->CallStaticVoidMethod(gIr.readerClass, gIr.postEvent, weak);
  env->DeleteLocalRef(weak);
  return OK;
}

void QueueRgba(const std::weak_ptr<Reader>& owner, const uint32_t* pixels,
               int width, int height, int64_t timestamp) {
  auto r = owner.lock();
  if (r == nullptr) return;
  JNIEnv* env = nullptr;
  bool attached = gIr.vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_EDETACHED;
  if (attached && gIr.vm->AttachCurrentThreadAsDaemon(&env, nullptr) != JNI_OK) return;
  if (env == nullptr) return;
  auto* image = new Image();
  image->width = r->width;
  image->height = r->height;
  image->timestampNs = timestamp;
  image->dataSpace = r->dataSpace;
  image->halFormat = r->halFormat;
  auto* output = reinterpret_cast<uint32_t*>(RgbaStorage(r, image));
  if (width == r->width && height == r->height && width > 0 && height > 0) {
    memcpy(output, pixels, static_cast<size_t>(width) * height * 4);
  } else {
    for (int y = 0; y < r->height; y++)
      for (int x = 0; x < r->width; x++)
        output[static_cast<size_t>(y) * r->width + x] = pixels[static_cast<size_t>(y * height / r->height) * width + x * width / r->width];
  }
  if (image->rgba != nullptr) gesher::bionic::ahb::MarkRgbaWritten(image->rgba);
  image->planes.push_back({0, static_cast<size_t>(r->width) * r->height * 4, r->width * 4, 4});
  EnqueueImage(env, r, image);
  if (attached) gIr.vm->DetachCurrentThread();
}

void ImageReader_init(JNIEnv* env, jobject thiz, jobject weakSelf, jint w, jint h, jint maxImages,
                      jlong usage, jint halFormat, jint dataSpace) {
  auto r = std::make_shared<Reader>();
  r->weakSelf = env->NewGlobalRef(weakSelf);
  r->width = w;
  r->height = h;
  r->maxImages = std::max(maxImages, 1);
  r->halFormat = halFormat;
  r->dataSpace = dataSpace;
  r->usage = usage;
  // RGBA readers, and PRIVATE ones (a GPU-sampled reader such as Flutter's
  // platform-view target: ImageReader.Builder with PRIVATE and GPU_SAMPLED_IMAGE)
  // take drawn frames through a native producer Surface. A PRIVATE reader also
  // keeps receiving camera frames by Surface identity (ReaderForSurface).
  if (halFormat == kHalRgba8888 || halFormat == kHalPrivate) {
    r->producer = gesher::media::MakeReaderSurface(w, h,
        [weak = std::weak_ptr<Reader>(r)](const uint32_t* pixels, int width, int height, int64_t timestamp) {
          QueueRgba(weak, pixels, width, height, timestamp);
        });
  }
  ScopedLocalRef<jobject> surface(env, r->producer != nullptr ? r->producer->JavaSurface(env)
      : env->NewObject(gIr.surfaceClass, gIr.surfaceCtor));
  if (surface.get() == nullptr) {
    env->DeleteGlobalRef(r->weakSelf);
    return;
  }
  r->surface = env->NewGlobalRef(surface.get());
  {
    std::lock_guard<std::mutex> lock(gReadersMutex);
    gReaders.push_back(r);
  }
  env->SetLongField(thiz, gIr.readerContext, reinterpret_cast<jlong>(new std::shared_ptr<Reader>(r)));
}

void ImageReader_close(JNIEnv* env, jobject thiz) {
  auto r = ReaderOf(env, thiz);
  if (r == nullptr) return;
  auto* holder = reinterpret_cast<std::shared_ptr<Reader>*>(env->GetLongField(thiz, gIr.readerContext));
  env->SetLongField(thiz, gIr.readerContext, 0);
  delete holder;
  {
    std::lock_guard<std::mutex> lock(gReadersMutex);
    gReaders.erase(std::remove(gReaders.begin(), gReaders.end(), r), gReaders.end());
  }
  if (r->producer != nullptr) r->producer->Close();
  {
    std::lock_guard<std::mutex> lock(r->mutex);
    for (Image* i : r->pending) delete i;
    r->pending.clear();
    for (void* buffer : r->pool) gesher::bionic::ahb::ReleaseRgbaBuffer(buffer);
    r->pool.clear();
    r->closed = true;
    env->DeleteGlobalRef(r->weakSelf);
    env->DeleteGlobalRef(r->surface);
    r->weakSelf = r->surface = nullptr;
  }
}

Image* ImageOf(JNIEnv* env, jobject image) {
  return reinterpret_cast<Image*>(env->GetLongField(image, gIr.imageBuffer));
}

void ReleaseImage(const std::shared_ptr<Reader>& r, Image* i) {
  // What the app drew with this buffer before closing the Image is what a rewrite
  // must wait for. Not under the reader's mutex: this takes ANGLE's lock.
  if (i->rgba != nullptr) gesher::bionic::ahb::NoteRgbaAppReleased(i->rgba);
  delete i;
  if (r == nullptr) return;
  {
    std::lock_guard<std::mutex> lock(r->mutex);
    r->acquired--;
  }
}

void ImageReader_releaseImage(JNIEnv* env, jobject thiz, jobject image) {
  Image* i = ImageOf(env, image);
  if (i == nullptr) return;
  env->SetLongField(image, gIr.imageBuffer, 0);
  ReleaseImage(ReaderOf(env, thiz), i);
}

jint ImageReader_imageSetup(JNIEnv* env, jobject thiz, jobject image) {
  auto r = ReaderOf(env, thiz);
  if (r == nullptr) {
    jniThrowException(env, "java/lang/IllegalStateException",
                      "ImageReader is not initialized or was already closed");
    return -1;
  }
  Image* i;
  {
    std::lock_guard<std::mutex> lock(r->mutex);
    if (r->acquired >= r->maxImages) return 2;  // ACQUIRE_MAX_IMAGES
    if (r->pending.empty()) return 1;           // ACQUIRE_NO_BUFS
    i = r->pending.front();
    r->pending.pop_front();
    r->acquired++;
  }
  env->SetLongField(image, gIr.imageBuffer, reinterpret_cast<jlong>(i));
  env->SetLongField(image, gIr.imageTimestamp, i->timestampNs);
  env->SetIntField(image, gIr.imageDataSpace, i->dataSpace);
  env->SetIntField(image, gIr.imageTransform, 0);
  env->SetIntField(image, gIr.imageScalingMode, 0);
  return 0;  // ACQUIRE_SUCCESS
}

jobject ImageReader_getSurface(JNIEnv* env, jobject thiz) {
  auto r = ReaderOf(env, thiz);
  return r != nullptr ? env->NewLocalRef(r->surface) : nullptr;
}

jint ImageReader_detachImage(JNIEnv* env, jobject, jobject, jboolean) {
  jniThrowException(env, "java/lang/UnsupportedOperationException",
                    "detaching images is not supported on Gesher");
  return -1;
}

// Lets go of the pooled buffers nothing references (no Image, HardwareBuffer or EGLImage).
void ImageReader_discardFreeBuffers(JNIEnv* env, jobject thiz) {
  auto r = ReaderOf(env, thiz);
  if (r == nullptr) return;
  std::lock_guard<std::mutex> lock(r->mutex);
  for (auto it = r->pool.begin(); it != r->pool.end();) {
    if (gesher::bionic::ahb::RgbaBufferUnshared(*it)) {
      gesher::bionic::ahb::ReleaseRgbaBuffer(*it);
      it = r->pool.erase(it);
    } else {
      ++it;
    }
  }
}

jobjectArray ImageReader_createImagePlanes(JNIEnv* env, jclass, jint, jobject, jint, jint, jint,
                                           jint, jint, jint) {
  jniThrowException(env, "java/lang/UnsupportedOperationException",
                    "GraphicBuffer images are not supported on Gesher");
  return nullptr;
}

void ImageReader_unlockGraphicBuffer(JNIEnv* env, jclass, jobject) {
  jniThrowException(env, "java/lang/UnsupportedOperationException",
                    "GraphicBuffer images are not supported on Gesher");
}

jobjectArray Image_createPlanes(JNIEnv* env, jobject thiz, jint numPlanes, jint, jlong) {
  Image* i = ImageOf(env, thiz);
  if (i == nullptr) {
    jniThrowException(env, "java/lang/IllegalStateException", "Image is not initialized");
    return nullptr;
  }
  int n = std::min<int>(numPlanes, static_cast<int>(i->planes.size()));
  jobjectArray planes = env->NewObjectArray(numPlanes, gIr.planeClass, nullptr);
  if (planes == nullptr) return nullptr;
  for (int p = 0; p < n; ++p) {
    const Plane& pl = i->planes[p];
    ScopedLocalRef<jobject> buffer(
        env, env->NewDirectByteBuffer(i->bytes() + pl.offset, static_cast<jlong>(pl.size)));
    ScopedLocalRef<jobject> plane(env, env->NewObject(gIr.planeClass, gIr.planeCtor, thiz,
                                                      pl.rowStride, pl.pixelStride,
                                                      buffer.get()));
    env->SetObjectArrayElement(planes, p, plane.get());
  }
  return planes;
}

jint Image_getWidth(JNIEnv* env, jobject thiz) {
  Image* i = ImageOf(env, thiz);
  return i != nullptr ? i->width : 0;
}

jint Image_getHeight(JNIEnv* env, jobject thiz) {
  Image* i = ImageOf(env, thiz);
  return i != nullptr ? i->height : 0;
}

jint Image_getFormat(JNIEnv*, jobject, jint readerFormat) { return readerFormat; }

jint Image_getFenceFd(JNIEnv*, jobject) { return -1; }

jobject Image_getHardwareBuffer(JNIEnv* env, jobject thiz) {
  Image* image = ImageOf(env, thiz);
  // Only RGBA pixels (drawn into the Surface, or a camera or decoder frame converted
  // to RGBA) can be handed out; a YUV or JPEG image has no such buffer.
  if (image == nullptr || image->rgba == nullptr) return nullptr;
  // An existing GPU form (an EGLImage the app kept from an earlier frame in this
  // buffer) takes this frame's pixels now, when the app asks for the image.
  gesher::bionic::ahb::FlushRgbaToGpu(image->rgba);
  return gesher::media::ReaderHardwareBuffer(env, image->rgba);
}

// --- frames into a reader ----------------------------------------------------------------

// NV12 (w x h) to planar or interleaved 4:2:0 (tw x th), nearest neighbour.
// A chroma pixel stride of two writes NV21 directly with u = chroma + 1,
// v = chroma, without temporary planes or a second interleaving pass.
void Nv12ToI420(const uint8_t* src, int w, int h, uint8_t* y, uint8_t* u, uint8_t* v, int tw,
                int th, int chromaPixelStride = 1) {
  const uint8_t* uv = src + static_cast<size_t>(w) * h;
  if (w == tw && h == th) {
    memcpy(y, src, static_cast<size_t>(w) * h);
  } else {
    for (int ty = 0; ty < th; ++ty) {
      int sy = static_cast<int>(static_cast<int64_t>(ty) * h / th);
      for (int tx = 0; tx < tw; ++tx)
        y[static_cast<size_t>(ty) * tw + tx] =
            src[static_cast<size_t>(sy) * w + static_cast<int64_t>(tx) * w / tw];
    }
  }
  int cw = (tw + 1) / 2, ch = (th + 1) / 2, scw = w / 2, sch = h / 2;
  for (int cy = 0; cy < ch; ++cy) {
    int sy = std::min(static_cast<int>(static_cast<int64_t>(cy) * sch / ch), sch - 1);
    for (int cx = 0; cx < cw; ++cx) {
      int sx = std::min(static_cast<int>(static_cast<int64_t>(cx) * scw / cw), scw - 1);
      size_t dst = (static_cast<size_t>(cy) * cw + cx) * chromaPixelStride;
      size_t source = static_cast<size_t>(sy) * w + sx * 2;
      u[dst] = uv[source];
      v[dst] = uv[source + 1];
    }
  }
}

inline uint8_t Clamp(int x) { return static_cast<uint8_t>(x < 0 ? 0 : x > 255 ? 255 : x); }

// NV12 (w x h) to RGBA rows of `stride` pixels (tw x th), BT.601 limited range.
void Nv12ToRgba(const uint8_t* src, int w, int h, uint8_t* dst, int stride, int tw, int th) {
  const uint8_t* uv = src + static_cast<size_t>(w) * h;
  if (w == tw && h == th && w > 0 && h > 0 && w % 2 == 0 && h % 2 == 0) {
    // One NV12 chroma pair belongs to four luma samples. With no scaling,
    // reuse its exact BT.601 integer terms and retain the destination stride.
    const auto pixel = [](uint8_t* out, int y, int red, int green, int blue) {
      const int luma = 298 * (y - 16);
      out[0] = Clamp((luma + red) >> 8);
      out[1] = Clamp((luma + green) >> 8);
      out[2] = Clamp((luma + blue) >> 8);
      out[3] = 255;
    };
    for (int sy = 0; sy < h; sy += 2) {
      const uint8_t* y0 = src + static_cast<size_t>(sy) * w;
      const uint8_t* y1 = y0 + w;
      const uint8_t* chroma = uv + static_cast<size_t>(sy / 2) * w;
      uint8_t* row0 = dst + static_cast<size_t>(sy) * stride * 4;
      uint8_t* row1 = row0 + static_cast<size_t>(stride) * 4;
      for (int sx = 0; sx < w; sx += 2) {
        const int d = chroma[sx] - 128, e = chroma[sx + 1] - 128;
        const int red = 409 * e + 128;
        const int green = -100 * d - 208 * e + 128;
        const int blue = 516 * d + 128;
        pixel(row0 + sx * 4, y0[sx], red, green, blue);
        pixel(row0 + (sx + 1) * 4, y0[sx + 1], red, green, blue);
        pixel(row1 + sx * 4, y1[sx], red, green, blue);
        pixel(row1 + (sx + 1) * 4, y1[sx + 1], red, green, blue);
      }
    }
    return;
  }
  for (int ty = 0; ty < th; ++ty) {
    int sy = ty * h / th;
    uint8_t* row = dst + static_cast<size_t>(ty) * stride * 4;
    for (int tx = 0; tx < tw; ++tx) {
      int sx = tx * w / tw;
      int c = src[sy * w + sx] - 16;
      int d = uv[(sy / 2) * w + (sx / 2) * 2] - 128;
      int e = uv[(sy / 2) * w + (sx / 2) * 2 + 1] - 128;
      row[tx * 4 + 0] = Clamp((298 * c + 409 * e + 128) >> 8);
      row[tx * 4 + 1] = Clamp((298 * c - 100 * d - 208 * e + 128) >> 8);
      row[tx * 4 + 2] = Clamp((298 * c + 516 * d + 128) >> 8);
      row[tx * 4 + 3] = 255;
    }
  }
}

// One frame into a reader: 1 for an unsupported format, NO_INIT after closure.
int QueueFrame(JNIEnv* env, const std::shared_ptr<Reader>& r, const uint8_t* nv12, int w, int h, int64_t ts,
                const uint8_t* jpeg, size_t jpegSize) {
  Image* i = new Image();
  i->timestampNs = ts;
  i->dataSpace = r->dataSpace;
  i->halFormat = r->halFormat;
  i->width = r->width;
  i->height = r->height;
  int tw = r->width, th = r->height;
  if (r->halFormat == kHalBlob) {
    if (jpeg == nullptr) {
      delete i;
      return 1;
    }
    i->data.assign(jpeg, jpeg + jpegSize);
    i->planes.push_back({0, jpegSize, 0, 0});
  } else if (r->halFormat == kHalRgba8888 || r->halFormat == kHalPrivate) {
    // RGBA, and PRIVATE too: a GPU-sampled reader's images are sampled as RGBA
    // (getHardwareBuffer); a PRIVATE image has no visible planes.
    Nv12ToRgba(nv12, w, h, RgbaStorage(r, i), tw, tw, th);
    if (i->rgba != nullptr) gesher::bionic::ahb::MarkRgbaWritten(i->rgba);
    i->planes.push_back({0, static_cast<size_t>(tw) * th * 4, tw * 4, 4});
  } else {
    // YUV_420_888: I420.
    size_t ySize = static_cast<size_t>(tw) * th;
    int cw = (tw + 1) / 2, ch = (th + 1) / 2;
    size_t cSize = static_cast<size_t>(cw) * ch;
    i->data.resize(ySize + 2 * cSize);
    Nv12ToI420(nv12, w, h, i->data.data(), i->data.data() + ySize,
               i->data.data() + ySize + cSize, tw, th);
    i->planes.push_back({0, ySize, tw, 1});
    i->planes.push_back({ySize, cSize, cw, 1});
    i->planes.push_back({ySize + cSize, cSize, cw, 1});
  }
  return EnqueueImage(env, r, i);
}

// MediaCodec already owns I420. Keep it native and write only the final Image
// storage, rather than interleaving NV12, copying a Java array and deinterleaving
// it again. Image planes remain independent, since applications may write them.
void CopyReaderPlane(const uint8_t* source, int stride, int width, int height,
                     uint8_t* target, int target_width, int target_height) {
  if (width == target_width && height == target_height) {
    if (stride == width) {
      memcpy(target, source, static_cast<size_t>(width) * height);
    } else {
      for (int y = 0; y < height; ++y)
        memcpy(target + static_cast<size_t>(y) * width,
               source + static_cast<size_t>(y) * stride, static_cast<size_t>(width));
    }
    return;
  }
  if (width > 0 && height > 0 && target_width > 0 && target_height > 0) {
    // Walk the exact floor(x * width / target_width) coordinates using a
    // quotient and remainder. This keeps nearest-neighbour pixels unchanged
    // without a division for every output byte or an allocated coordinate map.
    const int step = width / target_width, remainder = width % target_width;
    for (int y = 0; y < target_height; ++y) {
      const size_t row = static_cast<size_t>(static_cast<int64_t>(y) * height / target_height) * stride;
      uint8_t* out = target + static_cast<size_t>(y) * target_width;
      int source_x = 0;
      int64_t error = 0;
      for (int x = 0; x < target_width; ++x) {
        out[x] = source[row + source_x];
        source_x += step;
        error += remainder;
        if (error >= target_width) {
          error -= target_width;
          ++source_x;
        }
      }
    }
    return;
  }
  for (int y = 0; y < target_height; ++y) {
    const size_t row = static_cast<size_t>(static_cast<int64_t>(y) * height / target_height) * stride;
    for (int x = 0; x < target_width; ++x)
      target[static_cast<size_t>(y) * target_width + x] =
          source[row + static_cast<int64_t>(x) * width / target_width];
  }
}

int QueueVideoFrame(JNIEnv* env, const std::shared_ptr<Reader>& r,
                    const gesher::media::VideoFrame& frame, int64_t timestamp_ns) {
  // Validate the complete backing storage before forming any cropped pointer.
  // The old NV12 route discards an incomplete final chroma block; retain its
  // even visible extent and nearest-neighbour luma/chroma sampling exactly.
  if (frame.width <= 0 || frame.height <= 0 || frame.height == INT32_MAX ||
      frame.stride_y < frame.width || frame.stride_uv < (static_cast<int64_t>(frame.width) + 1) / 2 ||
      frame.crop_left < 0 || frame.crop_top < 0 ||
      frame.crop_right < frame.crop_left || frame.crop_right >= frame.width ||
      frame.crop_bottom < frame.crop_top || frame.crop_bottom >= frame.height)
    return BAD_VALUE;
  const uint64_t y_bytes = static_cast<uint64_t>(frame.stride_y) * frame.height;
  const uint64_t c_bytes = static_cast<uint64_t>(frame.stride_uv) * ((static_cast<uint64_t>(frame.height) + 1) / 2);
  if (y_bytes + 2 * c_bytes > frame.data.size()) return BAD_VALUE;
  const int w = frame.visible_width() & ~1, h = frame.visible_height() & ~1;
  if (w <= 0 || h <= 0) return BAD_VALUE;
  {
    std::lock_guard<std::mutex> lock(r->mutex);
    if (r->closed) return NO_INIT;
  }
  if (r->halFormat == kHalBlob) return 1;  // No JPEG bytes from a video decoder.

  const uint8_t* y = frame.y() + static_cast<size_t>(frame.crop_top) * frame.stride_y + frame.crop_left;
  const size_t chroma_offset = static_cast<size_t>(frame.crop_top / 2) * frame.stride_uv + frame.crop_left / 2;
  const uint8_t* u = frame.u() + chroma_offset;
  const uint8_t* v = frame.v() + chroma_offset;
  auto* image = new Image();
  image->width = r->width;
  image->height = r->height;
  image->timestampNs = timestamp_ns;
  image->dataSpace = r->dataSpace;
  image->halFormat = r->halFormat;
  const int tw = r->width, th = r->height;
  if (r->halFormat == kHalRgba8888 || r->halFormat == kHalPrivate) {
    uint8_t* const rgba = RgbaStorage(r, image);
    for (int ty = 0; ty < th; ++ty) {
      const int sy = static_cast<int>(static_cast<int64_t>(ty) * h / th);
      uint8_t* row = rgba + static_cast<size_t>(ty) * tw * 4;
      for (int tx = 0; tx < tw; ++tx) {
        const int sx = static_cast<int>(static_cast<int64_t>(tx) * w / tw);
        const int c = y[static_cast<size_t>(sy) * frame.stride_y + sx] - 16;
        const size_t chroma = static_cast<size_t>(sy / 2) * frame.stride_uv + sx / 2;
        const int d = u[chroma] - 128, e = v[chroma] - 128;
        row[tx * 4 + 0] = Clamp((298 * c + 409 * e + 128) >> 8);
        row[tx * 4 + 1] = Clamp((298 * c - 100 * d - 208 * e + 128) >> 8);
        row[tx * 4 + 2] = Clamp((298 * c + 516 * d + 128) >> 8);
        row[tx * 4 + 3] = 255;
      }
    }
    if (image->rgba != nullptr) gesher::bionic::ahb::MarkRgbaWritten(image->rgba);
    image->planes.push_back({0, static_cast<size_t>(tw) * th * 4, tw * 4, 4});
  } else {
    const size_t y_size = static_cast<size_t>(tw) * th;
    const int cw = (tw + 1) / 2, ch = (th + 1) / 2;
    const size_t c_size = static_cast<size_t>(cw) * ch;
    image->data.resize(y_size + 2 * c_size);
    CopyReaderPlane(y, frame.stride_y, w, h, image->data.data(), tw, th);
    CopyReaderPlane(u, frame.stride_uv, w / 2, h / 2, image->data.data() + y_size, cw, ch);
    CopyReaderPlane(v, frame.stride_uv, w / 2, h / 2, image->data.data() + y_size + c_size, cw, ch);
    image->planes.push_back({0, y_size, tw, 1});
    image->planes.push_back({y_size, c_size, cw, 1});
    image->planes.push_back({y_size + c_size, c_size, cw, 1});
  }
  // Close may race the unlocked conversion. EnqueueImage rechecks ownership
  // under the reader lock and releases the result if the consumer is gone.
  return EnqueueImage(env, r, image);
}

// CameraFrames.nativeDeliver: 0 delivered, 1 unsupported format, otherwise an
// Android status. A closed or missing consumer is NO_INIT, not a format mismatch.
gesher::devices::camera::TraceStats gDeliveryTrace{
    "JNI delivery (process cumulative)",
    {"validate", "pin arrays", "lookup target", "target/lock", "convert", "post", "release"}};

jint CameraFrames_deliver(JNIEnv* env, jclass, jobject surface, jbyteArray nv12, jint w, jint h,
                          jlong ts, jbyteArray jpeg) {
  gesher::devices::camera::TraceSample trace(gDeliveryTrace);
  if (surface == nullptr || nv12 == nullptr) return -1;
  const jsize size = env->GetArrayLength(nv12);
  const int64_t luma = static_cast<int64_t>(w) * h;
  // Rejected before the array is pinned, with the same -1 as absent input.
  if (w <= 0 || h <= 0 || w % 2 != 0 || h % 2 != 0 || size < luma + luma / 2) return -1;
  trace.Step(0);
  jbyte* frame = env->GetByteArrayElements(nv12, nullptr);
  if (frame == nullptr) return NO_MEMORY;
  jbyte* jpegBytes = jpeg != nullptr ? env->GetByteArrayElements(jpeg, nullptr) : nullptr;
  if (jpeg != nullptr && jpegBytes == nullptr) {
    env->ReleaseByteArrayElements(nv12, frame, JNI_ABORT);
    return NO_MEMORY;
  }
  trace.Step(1);
  jint result = NO_INIT;
  auto r = ReaderForSurface(env, surface);
  trace.Step(2);
  if (r != nullptr) {
    result = QueueFrame(env, r, reinterpret_cast<uint8_t*>(frame), w, h, ts,
                        reinterpret_cast<uint8_t*>(jpegBytes),
                        jpeg != nullptr ? env->GetArrayLength(jpeg) : 0);
    trace.Step(3);
  } else {
    ANativeWindow* window = ANativeWindow_fromSurface(env, surface);
    trace.Step(2);
    if (window != nullptr) {
      const auto yuv = gesher::media::QueueNdkReaderCameraFrame(
          window, reinterpret_cast<uint8_t*>(frame), size, w, h, ts);
      if (yuv.has_value()) {
        result = *yuv;
      } else {
        // A window: drawn at the window's size, RGBA.
        int ww = ANativeWindow_getWidth(window), wh = ANativeWindow_getHeight(window);
        if (ww <= 0 || wh <= 0) {
          ww = w;
          wh = h;
        }
        result = ANativeWindow_setBuffersGeometry(window, ww, wh, kHalRgba8888);
        ANativeWindow_Buffer buffer;
        if (result == OK) result = ANativeWindow_lock(window, &buffer, nullptr);
        trace.Step(3);
        if (result == OK) {
          Nv12ToRgba(reinterpret_cast<uint8_t*>(frame), w, h, static_cast<uint8_t*>(buffer.bits),
                     buffer.stride, std::min(buffer.width, ww), std::min(buffer.height, wh));
          trace.Step(4);
          result = ANativeWindow_unlockAndPost(window);
          trace.Step(5);
        }
      }
      ANativeWindow_release(window);
    }
  }
  if (jpegBytes != nullptr) env->ReleaseByteArrayElements(jpeg, jpegBytes, JNI_ABORT);
  env->ReleaseByteArrayElements(nv12, frame, JNI_ABORT);
  trace.Step(6);
  return result;
}

// CameraFrames.nativeToNv21: NV12 (w x h) as NV21 (tw x th), for YuvImage's JPEG encoder.
jbyteArray CameraFrames_toNv21(JNIEnv* env, jclass, jbyteArray nv12, jint w, jint h, jint tw,
                               jint th) {
  // NV12 requires complete 2x2 chroma blocks. Check in 64 bits before any
  // allocation or pin, including the Java array size limit for the output.
  int64_t inputSize = static_cast<int64_t>(w) * h;
  int64_t outputSize = static_cast<int64_t>(tw) * th;
  constexpr int64_t kMaxYuvPixels = INT32_MAX / 3 * 2;
  if (nv12 == nullptr || w <= 0 || h <= 0 || w % 2 != 0 || h % 2 != 0 ||
      tw <= 0 || th <= 0 || tw % 2 != 0 || th % 2 != 0 ||
      inputSize > kMaxYuvPixels || outputSize > kMaxYuvPixels ||
      env->GetArrayLength(nv12) < inputSize * 3 / 2) {
    jniThrowException(env, "java/lang/IllegalArgumentException", "bad frame");
    return nullptr;
  }
  std::vector<uint8_t> out(static_cast<size_t>(outputSize * 3 / 2));
  size_t ySize = static_cast<size_t>(outputSize);
  jbyte* frame = env->GetByteArrayElements(nv12, nullptr);
  if (frame == nullptr) return nullptr;
  Nv12ToI420(reinterpret_cast<uint8_t*>(frame), w, h, out.data(), out.data() + ySize + 1,
             out.data() + ySize, tw, th, 2);
  env->ReleaseByteArrayElements(nv12, frame, JNI_ABORT);
  jbyteArray result = env->NewByteArray(static_cast<jsize>(out.size()));
  if (result != nullptr) {
    env->SetByteArrayRegion(result, 0, static_cast<jsize>(out.size()),
                            reinterpret_cast<const jbyte*>(out.data()));
  }
  return result;
}

// CameraFrames.nativeIsReader: whether `surface` is an ImageReader's (Gesher's).
jboolean CameraFrames_isReader(JNIEnv* env, jclass, jobject surface) {
  return ReaderForSurface(env, surface) != nullptr;
}

// --- SurfaceUtils ----------------------------------------------------------------------

jint SurfaceUtils_detectSurfaceType(JNIEnv* env, jclass, jobject surface) {
  if (auto r = ReaderForSurface(env, surface)) return r->halFormat;
  ANativeWindow* window = ANativeWindow_fromSurface(env, surface);
  if (window == nullptr) return kBadValue;
  int format = ANativeWindow_getFormat(window);
  ANativeWindow_release(window);
  return format > 0 ? format : kHalRgba8888;
}

jint SurfaceUtils_detectSurfaceDataspace(JNIEnv* env, jclass, jobject surface) {
  if (auto r = ReaderForSurface(env, surface)) return r->dataSpace;
  return 0;
}

jint SurfaceUtils_detectSurfaceDimens(JNIEnv* env, jclass, jobject surface, jintArray dimens) {
  jint wh[2] = {0, 0};
  if (auto r = ReaderForSurface(env, surface)) {
    wh[0] = r->width;
    wh[1] = r->height;
  } else if (ANativeWindow* window = ANativeWindow_fromSurface(env, surface)) {
    wh[0] = ANativeWindow_getWidth(window);
    wh[1] = ANativeWindow_getHeight(window);
    ANativeWindow_release(window);
  } else {
    return kBadValue;
  }
  if (dimens == nullptr || env->GetArrayLength(dimens) < 2) return kBadValue;
  env->SetIntArrayRegion(dimens, 0, 2, wh);
  return 0;
}

jlong SurfaceUtils_detectSurfaceUsageFlags(JNIEnv* env, jclass, jobject surface) {
  if (auto r = ReaderForSurface(env, surface)) return r->usage;
  return kUsagePreview;
}

jlong SurfaceUtils_getSurfaceId(JNIEnv* env, jclass, jobject surface) {
  if (auto r = ReaderForSurface(env, surface)) return reinterpret_cast<jlong>(r.get());
  ANativeWindow* window = ANativeWindow_fromSurface(env, surface);
  if (window == nullptr) return 0;
  ANativeWindow_release(window);
  return reinterpret_cast<jlong>(window);
}

#define SURFACE "Landroid/view/Surface;"

const JNINativeMethod gImageReaderMethods[] = {
    {"nativeClassInit", "()V", GESHER_JNI(ImageReader_classInit)},
    {"nativeInit", "(Ljava/lang/Object;IIIJII)V", GESHER_JNI(ImageReader_init)},
    {"nativeClose", "()V", GESHER_JNI(ImageReader_close)},
    {"nativeReleaseImage", "(Landroid/media/Image;)V", GESHER_JNI(ImageReader_releaseImage)},
    {"nativeImageSetup", "(Landroid/media/Image;)I", GESHER_JNI(ImageReader_imageSetup)},
    {"nativeGetSurface", "()" SURFACE, GESHER_JNI(ImageReader_getSurface)},
    {"nativeDetachImage", "(Landroid/media/Image;Z)I", GESHER_JNI(ImageReader_detachImage)},
    {"nativeCreateImagePlanes",
     "(ILandroid/graphics/GraphicBuffer;IIIIII)[Landroid/media/ImageReader$ImagePlane;",
     GESHER_JNI(ImageReader_createImagePlanes)},
    {"nativeUnlockGraphicBuffer", "(Landroid/graphics/GraphicBuffer;)V",
     GESHER_JNI(ImageReader_unlockGraphicBuffer)},
    {"nativeDiscardFreeBuffers", "()V", GESHER_JNI(ImageReader_discardFreeBuffers)},
};

const JNINativeMethod gSurfaceImageMethods[] = {
    {"nativeCreatePlanes", "(IIJ)[Landroid/media/ImageReader$SurfaceImage$SurfacePlane;",
     GESHER_JNI(Image_createPlanes)},
    {"nativeGetWidth", "()I", GESHER_JNI(Image_getWidth)},
    {"nativeGetHeight", "()I", GESHER_JNI(Image_getHeight)},
    {"nativeGetFormat", "(I)I", GESHER_JNI(Image_getFormat)},
    {"nativeGetFenceFd", "()I", GESHER_JNI(Image_getFenceFd)},
    {"nativeGetHardwareBuffer", "()Landroid/hardware/HardwareBuffer;",
     GESHER_JNI(Image_getHardwareBuffer)},
};

const JNINativeMethod gSurfaceUtilsMethods[] = {
    {"nativeDetectSurfaceType", "(" SURFACE ")I", GESHER_JNI(SurfaceUtils_detectSurfaceType)},
    {"nativeDetectSurfaceDataspace", "(" SURFACE ")I",
     GESHER_JNI(SurfaceUtils_detectSurfaceDataspace)},
    {"nativeDetectSurfaceDimens", "(" SURFACE "[I)I", GESHER_JNI(SurfaceUtils_detectSurfaceDimens)},
    {"nativeDetectSurfaceUsageFlags", "(" SURFACE ")J",
     GESHER_JNI(SurfaceUtils_detectSurfaceUsageFlags)},
    {"nativeGetSurfaceId", "(" SURFACE ")J", GESHER_JNI(SurfaceUtils_getSurfaceId)},
};

const JNINativeMethod gCameraFramesMethods[] = {
    {"nativeDeliver", "(" SURFACE "[BIIJ[B)I", GESHER_JNI(CameraFrames_deliver)},
    {"nativeIsReader", "(" SURFACE ")Z", GESHER_JNI(CameraFrames_isReader)},
    {"nativeToNv21", "([BIIII)[B", GESHER_JNI(CameraFrames_toNv21)},
};

// --- android.media.PublicFormatUtils (frameworks/base's android_media_PublicFormatUtils
// over libui's PublicFormat.cpp, which Gesher does not build): ImageFormat <-> HAL
// format and dataspace, as ui/PublicFormat.cpp maps them.

namespace pf {
constexpr int kJpeg = 0x100, kDepthPointCloud = 0x101, kDepthJpeg = 0x69656963,
              kHeic = 0x48454946, kJpegR = 0x1005, kDepth16 = 0x44363159, kRawSensor = 0x20,
              kRawPrivate = 0x24, kRaw10 = 0x25, kRaw12 = 0x26, kRawDepth = 0x1002,
              kRawDepth10 = 0x1003, kYuv420 = 0x23, kNv21 = 0x11, kYv12 = 0x32315659;
constexpr int kHalY16 = 0x20363159, kHalRaw16 = 0x20, kHalRaw10 = 0x25;
constexpr int kDsUnknown = 0, kDsArbitrary = 1, kDsDepth = 0x1000, kDsDynamicDepth = 0x1002,
              kDsHeif = 0x1004, kDsJpegR = 0x1005, kDsJfif = 0x8C20000;
}  // namespace pf

jint PublicFormat_getHalFormat(JNIEnv*, jclass, jint format) {
  switch (format) {
    case pf::kJpeg:
    case pf::kDepthPointCloud:
    case pf::kDepthJpeg:
    case pf::kHeic:
    case pf::kJpegR:
      return kHalBlob;
    case pf::kDepth16:
      return pf::kHalY16;
    case pf::kRawSensor:
    case pf::kRawDepth:
      return pf::kHalRaw16;
    case pf::kRawDepth10:
      return pf::kHalRaw10;
    default:
      return format;  // the other public formats are their HAL formats
  }
}

jint PublicFormat_getHalDataspace(JNIEnv*, jclass, jint format) {
  switch (format) {
    case pf::kDepthPointCloud:
    case pf::kDepth16:
    case pf::kRawDepth:
    case pf::kRawDepth10:
      return pf::kDsDepth;
    case pf::kRawSensor:
    case pf::kRawPrivate:
    case pf::kRaw10:
    case pf::kRaw12:
      return pf::kDsArbitrary;
    case pf::kYuv420:
    case pf::kNv21:
    case pf::kYv12:
    case pf::kJpeg:
      return pf::kDsJfif;
    case pf::kDepthJpeg:
      return pf::kDsDynamicDepth;
    case pf::kHeic:
      return pf::kDsHeif;
    case pf::kJpegR:
      return pf::kDsJpegR;
    default:
      return pf::kDsUnknown;
  }
}

jint PublicFormat_getPublicFormat(JNIEnv*, jclass, jint halFormat, jint dataspace) {
  switch (halFormat) {
    case kHalBlob:
      switch (dataspace) {
        case pf::kDsDepth: return pf::kDepthPointCloud;
        case pf::kDsDynamicDepth: return pf::kDepthJpeg;
        case pf::kDsHeif: return pf::kHeic;
        case pf::kDsJpegR: return pf::kJpegR;
        default: return pf::kJpeg;
      }
    case pf::kHalY16:
      return dataspace == pf::kDsDepth ? pf::kDepth16 : halFormat;
    case pf::kHalRaw16:
      return dataspace == pf::kDsDepth ? pf::kRawDepth : pf::kRawSensor;
    case pf::kHalRaw10:
      return dataspace == pf::kDsDepth ? pf::kRawDepth10 : pf::kRaw10;
    default:
      return halFormat;
  }
}

const JNINativeMethod gPublicFormatUtilsMethods[] = {
    {"nativeGetHalFormat", "(I)I", GESHER_JNI(PublicFormat_getHalFormat)},
    {"nativeGetHalDataspace", "(I)I", GESHER_JNI(PublicFormat_getHalDataspace)},
    {"nativeGetPublicFormat", "(II)I", GESHER_JNI(PublicFormat_getPublicFormat)},
};

// --- android.hardware.Camera (the legacy API) --------------------------------------------
// Over the same devices as Camera2 (hwsvc2 track, ADR 0051): each native calls
// com.gesher.server.LegacyCamera (gesher-app.jar, on the boot class path) with the
// Camera; its exceptions reach the app as the natives' would.

jclass LegacyClass(JNIEnv* env) {
  static jclass cls = nullptr;
  if (cls == nullptr) {
    jclass local = env->FindClass("com/gesher/server/LegacyCamera");
    if (local == nullptr) return nullptr;
    cls = static_cast<jclass>(env->NewGlobalRef(local));
    env->DeleteLocalRef(local);
  }
  return cls;
}

jmethodID LegacyMethod(JNIEnv* env, const char* name, const char* sig) {
  jclass cls = LegacyClass(env);
  return cls != nullptr ? env->GetStaticMethodID(cls, name, sig) : nullptr;
}

#define LEGACY_CAMERA "Landroid/hardware/Camera;"

// A void call with the Camera and up to two more arguments.
template <typename... Args>
void LegacyVoid(JNIEnv* env, const char* name, const char* sig, jobject thiz, Args... args) {
  jmethodID m = LegacyMethod(env, name, sig);
  if (m != nullptr) env->CallStaticVoidMethod(LegacyClass(env), m, thiz, args...);
}

jint LegacyCamera_getNumberOfCameras(JNIEnv* env, jclass, jobject, jint) {
  jmethodID m = LegacyMethod(env, "count", "()I");
  return m != nullptr ? env->CallStaticIntMethod(LegacyClass(env), m) : 0;
}

void LegacyCamera_getCameraInfo(JNIEnv* env, jclass, jint id, jobject, jobject, jint,
                                jobject info) {
  jmethodID m = LegacyMethod(env, "info", "(ILandroid/hardware/Camera$CameraInfo;)V");
  if (m != nullptr) env->CallStaticVoidMethod(LegacyClass(env), m, id, info);
}

jint LegacyCamera_setup(JNIEnv* env, jobject thiz, jobject weakThis, jint id, jobject, jboolean,
                        jobject, jint) {
  jmethodID m = LegacyMethod(env, "setup", "(" LEGACY_CAMERA "Ljava/lang/Object;I)I");
  return m != nullptr ? env->CallStaticIntMethod(LegacyClass(env), m, thiz, weakThis, id)
                      : -19;  // -ENODEV
}

void LegacyCamera_release(JNIEnv* env, jobject thiz) {
  LegacyVoid(env, "release", "(" LEGACY_CAMERA ")V", thiz);
}

// lock, unlock, reconnect: nothing to do while open; they fail once disconnected.
void LegacyCamera_lock(JNIEnv* env, jobject thiz) {
  LegacyVoid(env, "lock", "(" LEGACY_CAMERA ")V", thiz);
}

void LegacyCamera_unlock(JNIEnv* env, jobject thiz) {
  LegacyVoid(env, "unlock", "(" LEGACY_CAMERA ")V", thiz);
}

void LegacyCamera_reconnect(JNIEnv* env, jobject thiz) {
  LegacyVoid(env, "reconnect", "(" LEGACY_CAMERA ")V", thiz);
}

void LegacyCamera_setPreviewSurface(JNIEnv* env, jobject thiz, jobject surface) {
  LegacyVoid(env, "setPreviewSurface", "(" LEGACY_CAMERA "Landroid/view/Surface;)V", thiz,
             surface);
}

void LegacyCamera_setPreviewTexture(JNIEnv* env, jobject thiz, jobject texture) {
  LegacyVoid(env, "setPreviewTexture", "(" LEGACY_CAMERA "Ljava/lang/Object;)V", thiz, texture);
}

void LegacyCamera_startPreview(JNIEnv* env, jobject thiz) {
  LegacyVoid(env, "startPreview", "(" LEGACY_CAMERA ")V", thiz);
}

void LegacyCamera_stopPreview(JNIEnv* env, jobject thiz) {
  LegacyVoid(env, "stopPreview", "(" LEGACY_CAMERA ")V", thiz);
}

jboolean LegacyCamera_previewEnabled(JNIEnv* env, jobject thiz) {
  jmethodID m = LegacyMethod(env, "previewEnabled", "(" LEGACY_CAMERA ")Z");
  return m != nullptr ? env->CallStaticBooleanMethod(LegacyClass(env), m, thiz) : JNI_FALSE;
}

void LegacyCamera_setHasPreviewCallback(JNIEnv* env, jobject thiz, jboolean installed,
                                        jboolean manual) {
  LegacyVoid(env, "setHasPreviewCallback", "(" LEGACY_CAMERA "ZZ)V", thiz, installed, manual);
}

void LegacyCamera_addCallbackBuffer(JNIEnv* env, jobject thiz, jbyteArray buffer, jint type) {
  LegacyVoid(env, "addCallbackBuffer", "(" LEGACY_CAMERA "[BI)V", thiz, buffer, type);
}

void LegacyCamera_autoFocus(JNIEnv* env, jobject thiz) {
  LegacyVoid(env, "autoFocus", "(" LEGACY_CAMERA ")V", thiz);
}

void LegacyCamera_cancelAutoFocus(JNIEnv* env, jobject thiz) {
  LegacyVoid(env, "cancelAutoFocus", "(" LEGACY_CAMERA ")V", thiz);
}

void LegacyCamera_takePicture(JNIEnv* env, jobject thiz, jint msgType) {
  LegacyVoid(env, "takePicture", "(" LEGACY_CAMERA "I)V", thiz, msgType);
}

void LegacyCamera_startSmoothZoom(JNIEnv* env, jobject thiz, jint value) {
  LegacyVoid(env, "startSmoothZoom", "(" LEGACY_CAMERA "I)V", thiz, value);
}

void LegacyCamera_startFaceDetection(JNIEnv* env, jobject thiz, jint type) {
  LegacyVoid(env, "startFaceDetection", "(" LEGACY_CAMERA "I)V", thiz, type);
}

jboolean LegacyCamera_enableShutterSound(JNIEnv* env, jobject thiz, jboolean enabled) {
  jmethodID m = LegacyMethod(env, "enableShutterSound", "(" LEGACY_CAMERA "Z)Z");
  return m != nullptr ? env->CallStaticBooleanMethod(LegacyClass(env), m, thiz, enabled) : JNI_FALSE;
}

void LegacyCamera_setDisplayOrientation(JNIEnv* env, jobject thiz, jint degrees) {
  LegacyVoid(env, "setDisplayOrientation", "(" LEGACY_CAMERA "I)V", thiz, degrees);
}

void LegacyCamera_stopSmoothZoom(JNIEnv* env, jobject thiz) {
  LegacyVoid(env, "stopSmoothZoom", "(" LEGACY_CAMERA ")V", thiz);
}

void LegacyCamera_stopFaceDetection(JNIEnv* env, jobject thiz) {
  LegacyVoid(env, "stopFaceDetection", "(" LEGACY_CAMERA ")V", thiz);
}

void LegacyCamera_enableFocusMoveCallback(JNIEnv* env, jobject thiz, jint enable) {
  LegacyVoid(env, "enableFocusMoveCallback", "(" LEGACY_CAMERA "I)V", thiz, enable);
}

void LegacyCamera_setPreviewCallbackSurface(JNIEnv* env, jobject thiz, jobject surface) {
  LegacyVoid(env, "setPreviewCallbackSurface", "(" LEGACY_CAMERA "Landroid/view/Surface;)V", thiz, surface);
}

void LegacyCamera_setParameters(JNIEnv* env, jobject thiz, jstring params) {
  LegacyVoid(env, "setParameters", "(" LEGACY_CAMERA "Ljava/lang/String;)V", thiz, params);
}

jstring LegacyCamera_getParameters(JNIEnv* env, jobject thiz) {
  jmethodID m = LegacyMethod(env, "getParameters", "(" LEGACY_CAMERA ")Ljava/lang/String;");
  return m != nullptr
             ? static_cast<jstring>(env->CallStaticObjectMethod(LegacyClass(env), m, thiz))
             : nullptr;
}

void LegacyCamera_setAudioRestriction(JNIEnv* env, jobject thiz, jint mode) {
  LegacyVoid(env, "setAudioRestriction", "(" LEGACY_CAMERA "I)V", thiz, mode);
}

jint LegacyCamera_getAudioRestriction(JNIEnv* env, jobject thiz) {
  jmethodID m = LegacyMethod(env, "getAudioRestriction", "(" LEGACY_CAMERA ")I");
  return m != nullptr ? env->CallStaticIntMethod(LegacyClass(env), m, thiz) : 0;
}

const JNINativeMethod gLegacyCameraMethods[] = {
    {"_getNumberOfCameras", "(Landroid/os/Parcel;I)I", GESHER_JNI(LegacyCamera_getNumberOfCameras)},
    {"_getCameraInfo",
     "(ILandroid/content/res/CameraCompatibilityInfo;Landroid/os/Parcel;ILandroid/hardware/"
     "Camera$CameraInfo;)V",
     GESHER_JNI(LegacyCamera_getCameraInfo)},
    {"native_setup",
     "(Ljava/lang/Object;ILandroid/content/res/CameraCompatibilityInfo;ZLandroid/os/Parcel;I)I",
     GESHER_JNI(LegacyCamera_setup)},
    {"native_release", "()V", GESHER_JNI(LegacyCamera_release)},
    {"unlock", "()V", GESHER_JNI(LegacyCamera_unlock)},
    {"lock", "()V", GESHER_JNI(LegacyCamera_lock)},
    {"reconnect", "()V", GESHER_JNI(LegacyCamera_reconnect)},
    {"setPreviewSurface", "(Landroid/view/Surface;)V", GESHER_JNI(LegacyCamera_setPreviewSurface)},
    {"setPreviewTexture", "(Landroid/graphics/SurfaceTexture;)V",
     GESHER_JNI(LegacyCamera_setPreviewTexture)},
    {"startPreview", "()V", GESHER_JNI(LegacyCamera_startPreview)},
    {"_stopPreview", "()V", GESHER_JNI(LegacyCamera_stopPreview)},
    {"previewEnabled", "()Z", GESHER_JNI(LegacyCamera_previewEnabled)},
    {"setHasPreviewCallback", "(ZZ)V", GESHER_JNI(LegacyCamera_setHasPreviewCallback)},
    {"_addCallbackBuffer", "([BI)V", GESHER_JNI(LegacyCamera_addCallbackBuffer)},
    {"setPreviewCallbackSurface", "(Landroid/view/Surface;)V",
     GESHER_JNI(LegacyCamera_setPreviewCallbackSurface)},
    {"native_autoFocus", "()V", GESHER_JNI(LegacyCamera_autoFocus)},
    {"native_cancelAutoFocus", "()V", GESHER_JNI(LegacyCamera_cancelAutoFocus)},
    {"enableFocusMoveCallback", "(I)V", GESHER_JNI(LegacyCamera_enableFocusMoveCallback)},
    {"native_takePicture", "(I)V", GESHER_JNI(LegacyCamera_takePicture)},
    {"startSmoothZoom", "(I)V", GESHER_JNI(LegacyCamera_startSmoothZoom)},
    {"stopSmoothZoom", "()V", GESHER_JNI(LegacyCamera_stopSmoothZoom)},
    {"setDisplayOrientation", "(I)V", GESHER_JNI(LegacyCamera_setDisplayOrientation)},
    {"_enableShutterSound", "(Z)Z", GESHER_JNI(LegacyCamera_enableShutterSound)},
    {"_startFaceDetection", "(I)V", GESHER_JNI(LegacyCamera_startFaceDetection)},
    {"_stopFaceDetection", "()V", GESHER_JNI(LegacyCamera_stopFaceDetection)},
    {"native_setParameters", "(Ljava/lang/String;)V", GESHER_JNI(LegacyCamera_setParameters)},
    {"native_getParameters", "()Ljava/lang/String;", GESHER_JNI(LegacyCamera_getParameters)},
    {"setAudioRestriction", "(I)V", GESHER_JNI(LegacyCamera_setAudioRestriction)},
    {"getAudioRestriction", "()I", GESHER_JNI(LegacyCamera_getAudioRestriction)},
};
// ImageReader's static initializer loads libmedia_jni.so: when no other part of
// Gesher provides it, an empty one does (the natives are registered here).
jint MediaJniOnLoad(JavaVM*, void*) { return JNI_VERSION_1_6; }

const gesher_builtin_symbol kMediaJni[] = {
    {"JNI_OnLoad", reinterpret_cast<void*>(&MediaJniOnLoad)},
};

}  // namespace

int QueueImageReaderVideoFrame(JNIEnv* env, jobject surface,
                               const gesher::media::VideoFrame& frame,
                               int64_t timestamp_ns) {
  auto reader = ReaderForSurface(env, surface);
  return reader != nullptr ? QueueVideoFrame(env, reader, frame, timestamp_ns) : NO_INIT;
}

void LogCameraDeliveryTrace() {
  gDeliveryTrace.Log();
}

int register_gesher_camera_frames(JNIEnv* env) {
  RegisterGesherNatives(env, "android/media/ImageReader", gImageReaderMethods,
                        NELEM(gImageReaderMethods));
  RegisterGesherNatives(env, "android/media/ImageReader$SurfaceImage", gSurfaceImageMethods,
                        NELEM(gSurfaceImageMethods));
  RegisterGesherNatives(env, "android/hardware/camera2/utils/SurfaceUtils", gSurfaceUtilsMethods,
                        NELEM(gSurfaceUtilsMethods));
  RegisterGesherNatives(env, "com/gesher/server/CameraFrames", gCameraFramesMethods,
                        NELEM(gCameraFramesMethods));
  RegisterGesherNatives(env, "android/media/PublicFormatUtils", gPublicFormatUtilsMethods,
                        NELEM(gPublicFormatUtilsMethods));
  RegisterGesherNatives(env, "android/hardware/Camera", gLegacyCameraMethods,
                        NELEM(gLegacyCameraMethods));
  if (dlopen("libmedia_jni.so", RTLD_NOW) == nullptr) {
    gesher_register_builtin_library("libmedia_jni.so", kMediaJni,
                                    sizeof(kMediaJni) / sizeof(kMediaJni[0]));
  }
  return 0;
}

}  // namespace android
