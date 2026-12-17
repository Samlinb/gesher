# Media: sound and video (roadmap phase 8, media track)

Design: [0042](decisions/0042-media-audio-engine-and-codecs.md). Tests:
`tests/windows/tracks/38-media.ps1` (dot-sourced by `run-tests.ps1`), with
`media_probe.exe` and `tests/apps/mediaapp` (`mediaapp.apk`, built by
`.github/workflows/media.yml` against the run's framework classes).

RGBA and PRIVATE `ImageReader` surfaces accept Canvas, NDK and EGL producers
through the in-process `QueueSurface`; a PRIVATE reader (what Flutter's
platform views create: `ImageReader.Builder`, PRIVATE, `GPU_SAMPLED_IMAGE`)
is drawn into with `lockHardwareCanvas`, `lockCanvas` or EGL like an RGBA one.
Every `unlockCanvasAndPost` of a hardware canvas is a frame with its own
`onImageAvailable`, however soon after the last: hwui's one-frame-per-vsync
skip (a frame within 2 ms of the last swap) applies to window surfaces only,
not to a surface that does not queue to the window composer
(`patches/frameworks/base/0787`): an ImageReader's or a SurfaceTexture's
`QueueSurface` reports `NATIVE_WINDOW_QUEUES_TO_WINDOW_COMPOSER` 0, a
SurfaceView's reports 1 (as on Android, where it is composited into the window)
and keeps the pacing. (A Surface parceled to another process, as a browser's
GPU process draws into its SurfaceView's, is a forwarding `QueueSurface` there
that reports 0 whatever the source is: the parcel carries no such flag, so
hwui in the producer's process does not pace its frames by vsync and the
consumer paces what it shows.)

Gesher's ordinary `QueueSurface` keeps two writable slots available before
the first frame, with the Android default of one outstanding write after
publication. A producer can request two outstanding writes with
`NATIVE_WINDOW_SET_BUFFER_COUNT` of three, including the latest-frame slot.
A count of zero restores the default. A larger count, up to Android's 64
BufferQueue slots, is accepted and clamped to the two producer slots the queue
backs; `NATIVE_WINDOW_MAX_BUFFER_COUNT` reports those backed buffers (three,
counting the latest frame). Reducing the count below current ownership, or a count no BufferQueue
accepts, returns `EINVAL`. A CPU lock counts as a dequeued slot. A foreign or
double buffer return also returns `EINVAL`. A further dequeue returns
`INVALID_OPERATION` (`ENOSYS`) at the negotiated limit after publication, at
once, as BufferQueue refuses it. When no slot is free otherwise (both initial
slots occupied, or a single-buffer SurfaceTexture's buffer still held by its
consumer), the dequeue, or CPU lock, follows BufferQueue's blocking mode: a
queue whose consumer the app controls (an ImageReader's, a SurfaceTexture's)
returns `WOULD_BLOCK` (`EAGAIN`) at once, as Android does for an app's
producer there; a SurfaceView's queue (its consumer is the window composer)
waits until another producer queues or cancels a slot; once a producer sets a
dequeue timeout that is not negative (`NATIVE_WINDOW_SET_DEQUEUE_TIMEOUT`, as
hwui does) the queue waits, at most that long each time, and then returns
`TIMED_OUT` (`ETIMEDOUT`); a negative timeout means no limit where the queue
waits and keeps `WOULD_BLOCK` where it does not; swap interval 0 (async mode)
never waits. Abandonment wakes a waiting producer with `NO_INIT`;
`NATIVE_WINDOW_API_DISCONNECT` frees the producer's slots and wakes it, and a
buffer it dequeued before disconnecting is refused with `NO_INIT` when
returned (not published). A CPU lock whose release fence fails cancels its
buffer and returns an error. Since a queued frame is
copied when it is queued, a slot returns as soon as its frame is queued and
the consumer's frames never hold producer slots: a producer never writes a
buffer a consumer reads (no tearing), and only a single buffer can make a
producer wait for the consumer. Fence descriptors follow Android's ownership:
`queueBuffer` waits for its acquire fence before the copy (the consumer's
read) and closes it; `cancelBuffer`'s fence stays with the slot's storage and
the next `dequeueBuffer` of that storage returns it to its producer, while a
CPU lock (and a dequeue that takes no fence, as hwui's CPU pipeline) waits for
it and closes it; a refused return, abandonment or the queue's destruction
closes it. Gesher's fence descriptors are native fences
(`eglDupNativeFenceFDANDROID`), which complete before they are exported.
CPU locks share the limit and keep their own pixel storage. Cancellation preserves the published
frame and invalidates cancelled pixels for partial CPU redraw. Single-buffer
SurfaceTexture still admits one producer until its consumer releases the frame.
`tests/media/surface_buffer_queue_contract_test.cc` checks these on Windows,
with concurrent producers whose every frame must be one producer's pattern,
and `tests/dex-graphics/gesher/ImageReaderSlotsTest.java` checks an
ImageReader's `maxImages` (`IllegalStateException` past it), slot return on
`Image.close`, concurrent Canvas frames without tearing and a producer of a
closed reader.

RGBA images (RGBA readers, PRIVATE readers, and what is drawn into either's
Surface) live in a per-reader pool of `AHardwareBuffer`s that repeat across
frames, the one released longest ago being written next. A reader whose usage
has neither `GPU_SAMPLED_IMAGE` nor PRIVATE format (a camera QR scanner's)
gets CPU-only buffers (usage `CPU_READ_OFTEN`, reported as such, and neither
ANGLE nor the GPU thread is started for it). Where an app keeps an EGLImage of
a buffer after closing its Image and HardwareBuffer (Flutter's texture cache),
the buffer is written again like an Android BufferQueue slot, and the new
frame reaches the texture when `Image.getHardwareBuffer` next takes it. The
texture is shared between the GPU thread's Direct3D device and ANGLE's with no
keyed mutex, so each buffer has a release fence, as Android's slots do: when an
app-facing holder (the Image, a Java HardwareBuffer) lets go of a buffer an app
made an EGLImage of, a fence is queued on ANGLE's device (`CreateAngleFence`:
ANGLE's own context dispatch flushes and registers a DXGI completion event, no
wait) and kept on the buffer. The write waits for that fence only (the pool
rewrites the buffer released longest ago, so it has normally signalled long
ago, and the device is not drained of the app's next frame). Draws the app
made before it let go have sampled the old frame when the new one is written;
draws after the write see the new one (the upload completes before
`getHardwareBuffer` returns). Not ordered: draws the app issues with a kept
EGLImage after it let go and before the rewrite, and another thread's racing
with the call. `ImageReaderPrivateTest` runs the sequence with an
EGLImage kept across the rewrite.
Its images report the reader's PRIVATE format and have no CPU planes
(`getPlanes()` is empty, as Android's). Their pixels are RGBA whatever
produced them: a drawn frame, a camera frame (converted from NV12) or a
decoder's output (a decoder renders to the reader's native window, so it
arrives as a Surface frame). The reader keeps a pool of RGBA AHardwareBuffers
and writes each frame into the first one that no Image, `HardwareBuffer` or
other app reference holds, so the buffers, and their `AHardwareBuffer_getId`s,
repeat across frames and an app's per-id texture caches keep hitting; a pool
whose buffers are all held grows (and is trimmed past twice `maxImages` + 2).
As on Android, where a BufferQueue slot is rewritten once its Image is closed
even while a consumer still maps it, a buffer whose only other references are
the app's EGLImages is reused. Its new pixels reach the texture those EGLImages
share when the app next takes the image (`Image.getHardwareBuffer()`), on the
GPU thread in order with the compositor, so frames that are dropped cost no
upload. Without a GPU device (ANGLE/Direct3D 11 unavailable) the buffers are
CPU-only (logged once; `eglCreateImageKHR` refuses them) and readers work as
before; if even that allocation fails a frame stays in process memory and has
no HardwareBuffer. `discardFreeBuffers()` lets go of the buffers nothing holds.
`Image.getHardwareBuffer()` wraps the image's pooled buffer, holding a
reference (`HardwareBuffer.getId()`/`getUsage()` agree with
`AHardwareBuffer_getId`/`describe`); `Bitmap.wrapHardwareBuffer()` converts it
to an immutable software bitmap that remains drawable after the image or buffer
closes. `Image.getFence()` is the empty fence (the image is complete when
queued); `SyncFence`'s natives work over Gesher's native fences (an
`eglDupNativeFenceFDANDROID` descriptor): `isValid`, `awaitForever` and `await`
are real, `getSignalTime` is `SIGNAL_TIME_PENDING` while pending and
`SIGNAL_TIME_INVALID` once signaled, since the fence records no time. This supports
Flutter's platform-view display path without changing the application's APK.
An NDK library imports a buffer with `AHardwareBuffer_fromHardwareBuffer`
(`compat/bionic/hardware_buffer_java.cc`): the image's pooled AHardwareBuffer
(RGBA8888, `GPU_SAMPLED_IMAGE | CPU_READ_OFTEN`), no reference taken (it lives
as long as the Java object, as the NDK says). It describes, locks and
becomes an EGLImage (`EGL_NATIVE_BUFFER_ANDROID`) like any other
AHardwareBuffer, which is how Flutter's raster thread samples a platform view.
`AHardwareBuffer_toHardwareBuffer` is not provided. Tested by
`tests/dex-graphics/gesher/ImageReaderPrivateTest.java` with
`tests/native/reader_buffer_test.c`.
Java `HardwareBuffer.create()` and `isSupported()` use the NDK allocator and its
format, size and usage checks. App-allocated buffers can be borrowed through
`AHardwareBuffer_fromHardwareBuffer`, with an explicit NDK acquire when they
must outlive Java close. A Java HardwareBuffer travels in a Parcel
(`writeToParcel` and `CREATOR`): the buffer's description and a duplicate of
its shared-memory descriptor, imported on the reading side as a buffer over the
same storage (`ahb::WriteHardwareBufferParcel` and `ReadHardwareBufferParcel`
in `compat/bionic/hardware_buffer_java.cc`); a parcel that does not allow file
descriptors is refused with `BadParcelableException`. A received RGBA buffer
can be wrapped as a hardware bitmap like an ImageReader image's. Protected
content and wrapping app-allocated buffers as hardware bitmaps are unsupported.
Other ImageReader formats retain the direct CameraFrames delivery path
(YUV_420_888 as I420, JPEG bytes). See the
[Otzaria regression evidence](research/otzaria-imagereader-validation-2026-11-07.json).

## Pieces

| Piece | Where |
|---|---|
| The audio engine: tracks (PCM 8/16/24/32-bit and float, any rate, 1..24 channels), a windowed-sinc resampler, the mix per stream volume group, events (markers, periodic positions, end, underrun) | `compat/media/audio/engine.{h,cc}` |
| Outputs: WASAPI shared mode (one render stream and Windows audio session per group in use; the session volume is the Android stream volume, the volume mixer's changes come back), a WAV capture (`GESHER_AUDIO_CAPTURE`), nothing (`GESHER_AUDIO=null`, or no endpoint) | `compat/media/audio/sink_wasapi.cc`, `sink_file.cc` |
| The device's shared audio state: stream indexes and mutes, master volume and mute, active streams, audio session ids, in a named mapping per `ANDROID_DATA` | `compat/media/audio/shared_state.{h,cc}` |
| `android.media.AudioTrack`'s natives | `compat/media/jni/audio_track_jni.cc` |
| `AudioSystem`'s (the output's rate and frame count, stream volumes, devices and routing, session and player ids, isStreamActive), the audio policy's (`AudioProductStrategy`); AudioRecord is described under Recording below | `compat/media/jni/audio_system_jni.cc` |
| Stand-ins for every other native of these classes (zero, false, null), found by reflection | `compat/media/jni/jni_util.cc` (`RegisterStandins`) |
| Registration: one row in libandroid_runtime's table (`gesher_media`, `android::register_gesher_media`) | `compat/framework/android_runtime.cc` |
| The system server's `audio` service: stream volumes (aliases as on a phone, set, adjust, mute), the ringer mode, the audio mode, audio focus across apps (a stack: losses and the gain back), players' ids, isMusicActive | `app/java/com/gesher/server/AudioService.java` (registered in `Services.java`) |
| AOSP's extractors (MP3, MPEG-4, Ogg, FLAC, WAV, ADTS) and their foundation (libstagefright_foundation without IMemory, id3, esds, metadatautils, NdkMediaFormat), the open decoders (mp3dec, Tremolo, libopus, libFLAC), built for Windows | `cmake/aosp/media_codecs.cmake`; `aosp.lock` (`frameworks/av-media`, `frameworks/native-media`, `system/media`, `external/tremolo`, `external/libopus`, `external/flac`, `external/libwebm`); what bionic or Linux gave them: `compat/media/aosp` |
| Data sources: file descriptors (assets, raw resources, content URIs), paths, http(s) over WinHTTP (range requests, the Windows proxy and certificate store), MediaDataSource | `compat/media/player/data_source.{h,cc}`, `http_source.cc`, `jni/media_player_jni.cc` (`JavaDataSource`) |
| The extractor wrapper (the plugins' sniffers, the most confident wins; track and file formats as AMediaFormat) | `compat/media/player/extractor.{h,cc}` |
| Decoders: MP3, Vorbis, Opus, PCM, G.711 in-tree; AAC through Media Foundation's MFT (loaded at run time) | `compat/media/player/decoder.{h,cc}`, `mf_decoder.cc`, `decode_file.cc` |
| The player: libmedia MediaPlayer's states and rules, a playback thread (extractor, decoder, an engine track), seek, pause, looping, completion | `compat/media/player/player.{h,cc}` |
| MediaPlayer's, MediaMetadataRetriever's and SoundPool's natives, in the builtin `libmedia_jni.so`, `libsoundpool.so` (and `libaudioeffect_jni.so`: stand-ins) | `compat/media/jni/media_player_jni.cc`, `media_jni_others.cc`, `soundpool_jni.cc`, `media_jni.cc` |
| AAudio and OpenSL ES for apps' ELF libraries (bionic shim symbols) | `compat/media/ndk/aaudio.cc`, `opensles.cc` |
| Default ringtone, notification and alarm sounds (synthesized), installed as `$ANDROID_ROOT/media/audio`, the settings pointing at them | `compat/media/sounds/gen-system-sounds.sh`, `AudioService.putDefaultSounds`, `tools/package/gesher.iss`, `gesher-app.ps1` |
| Build | `cmake/aosp/media.cmake` (OBJECT libraries linked into dalvikvm; `media_probe`) |

## How a sound plays

`new AudioTrack(...)` → `native_setup` creates an engine `Track` (format,
rate, channels, the stream type from the attributes, the buffer size); writes
copy into its ring (streaming) or its static buffer. The engine's thread wakes
for WASAPI refill events or a 10 ms timer and mixes each stream group at the output's rate,
resampling and converting channels, applies the track's volume (ramped) and
the master volume, and gives the mix to the sink. WASAPI applies the stream
volume as the session's; the capture applies it in software. Positions count
the source frames the resampler has passed; `stop()` drains a streaming track,
then it reports stopped.

Stream volumes: the system server's AudioService calls
`AudioSystem.initStreamVolume` / `setStreamVolumeIndex` (as it calls
AudioFlinger on a phone); the natives write the shared state, which every
app process's engine reads (a generation counter, checked every period). The
Windows volume mixer writes back to it (`IAudioSessionEvents`), so
`getStreamVolume` shows what the user set there. Indexes map linearly to the
session volume (index / max), which is what the mixer's slider shows. Gesher
starts every stream at its maximum, as Windows starts an app's session.

## How a file plays

`MediaPlayer.setDataSource` makes a data source (a file descriptor is
duplicated, as an asset's or a raw resource's `AssetFileDescriptor` is closed
right after; an http(s) URL is fetched at prepare, in 256 KB range requests);
`prepare` (or `prepareAsync`) starts the playback thread: every extractor's
sniffer is asked, the most confident opens the data, the first audio track
with a decoder is chosen, and `MEDIA_PREPARED` goes back. `start` creates an
engine track at the decoder's rate, channels and PCM format (the stream type
from the attributes) and the thread decodes into it; `pause` pauses the track;
`seekTo` reads from the new time (the extractor's seek), flushes the decoder
and the track; at the end the track drains, then `MEDIA_PLAYBACK_COMPLETE`,
or, looping, the reader starts over without stopping the track. Positions
come from the track's played frames, mapped to media time per segment (a
seek or a loop starts one). The states and their rules are libmedia
MediaPlayer's: a call in the wrong state gives `MEDIA_ERROR (-38, 0)` (start,
pause, ...) or an exception (setDataSource, prepare), as on a device.

SoundPool decodes a sound whole on its loader thread (`SAMPLE_LOADED` when
done) and plays each stream as a static engine track; MediaMetadataRetriever
reads the container's and the tracks' formats (tags, MIME type, duration,
sample rate, album art). Ringtones are MediaPlayers of the default sound's
file (`Settings.System.RINGTONE` and the rest point at Gesher's sounds).
AAudio's and OpenSL ES' streams and players are engine tracks (a data
callback, or the buffer queue's callback, called from a thread set up for
the app's ELF code) or players.

## Running by hand

- `set GESHER_AUDIO_CAPTURE=C:\some\dir\` (or a `.wav` path): the process's
  output goes to `audio-<pid>.wav` there instead of the speakers;
  `media_probe analyze file.wav` lists its sounds.
- `set GESHER_AUDIO=null`: nothing is heard (paced by the clock).
- `media_probe wasapi` checks the default endpoint (silent unless
  `GESHER_PROBE_AUDIBLE` is set); `media_probe mf` lists Media Foundation's
  decoders.

## Video (stage 2, ADR 0052)

- **Decoders** (`compat/media/video`): `VideoDecoder` gives I420 frames in
  presentation order. `mf_video.cc`: Media Foundation's synchronous decoder
  MFTs (H.264, and H.265/VP8/VP9/AV1/MPEG-4/H.263 where the machine has them),
  NV12 output converted to I420; `soft_video*.cc`: AOSP's software decoders for
  the rest ("Software video decoders" below). `VideoDecoder::Available()` is
  what MediaCodecList lists (Media Foundation's first; `GESHER_VIDEO_DECODERS=soft`
  lists the software ones only). `render.cc`: a frame into any Surface's
  ANativeWindow (RGBA, BT.601 limited range).
- **MediaCodec / MediaCodecList** (`jni/media_codec_jni.cc`): 8 input and 8
  output slots per codec as direct ByteBuffers, a worker thread, synchronous
  dequeue and the callback model; video output as tight I420
  (`COLOR_FormatYUV420Planar`, `getOutputImage` as YUV_420_888), audio as
  16-bit PCM (float when asked); codec-config buffers become csd-N; with a
  Surface, `releaseOutputBuffer(i, true)` draws the frame. Codec names
  `c2.gesher.<codec>.decoder`. MediaExtractor's H.264/H.265 formats carry
  csd-0/csd-1 as Annex B parameter sets (as NuMediaExtractor's do).
  For QueueSurface-backed SurfaceView/TextureView outputs,
  `setVideoScalingMode` switches between full-frame scale-to-fit and centered
  aspect-preserving crop. The mode travels with the released frame, including
  through Surface parcels; display resize recomputes the crop without modifying
  its decoded pixels. TextureView's bitmap readback uses the view's crop before
  scaling to the requested Bitmap size. Raw SurfaceTexture GL consumers and
  ImageReader pixel storage remain unchanged. See the [contract and validation
  report](research/codec-video-scaling-2026-11-22.md) for the bounded M05 scope.
- **NDK MediaCodec** (`ndk/media_codec.cc`): `libmediandk.so` exposes creation,
  synchronous buffers, asynchronous notifications, output formats and encoder
  input surfaces through the same JNI-free `codec/codec_engine.{h,cc}` used by
  Java MediaCodec. Decoder and encoder selection uses the actual shared codec
  registry; encrypted input reports unsupported. Native callbacks run on one
  serialized notification thread with guest TLS initialized, and may flush,
  stop or delete their codec. Flush invalidates notifications from the preceding
  execution, including events posted after a restart. The callback recipient
  owns each output-format object. Persistent NDK input surfaces keep one active
  encoder lease and can be reused after that consumer stops; each
  `createInputSurface` makes a new producer. As on Android's CodecHandler
  looper, one notification thread per codec runs both the asynchronous
  callbacks and rendered-frame callbacks, which never overlap; rendered-frame
  samples coalesce to the latest one; a synchronous codec's callbacks continue
  after flush, an asynchronous one's after the next start. `setParameters`
  hands a configured video encoder's `request-sync` and `video-bitrate` to the
  worker, which applies them once it runs (before start and after flush too,
  as MediaCodec forwards them to the component), and ignores keys
  a codec cannot apply (`low-latency`, `vendor.*`, `time-offset-us` and
  encoder controls sent to a decoder), as components do. It reports
  `drop-input-frames=1` (suspending a surface encoder's input) as unsupported
  and a sync or bitrate control before configure, after a codec failure or
  after the end of stream as `AMEDIA_ERROR_UNKNOWN`. Gesher bounds what `configure` may allocate:
  `max-input-size` above 64 MiB, and for video a missing width or height or
  one above 8192, return `AMEDIA_ERROR_INVALID_PARAMETER`; these are Gesher
  resource limits, not Android ones. The `AMEDIACODEC_KEY_*` parameter names are exported as data
  objects. As in Android's NdkMediaCodec, codec state errors are reported as
  `AMEDIA_ERROR_UNKNOWN`, an unavailable format is an owned empty
  `AMediaFormat` and a rejected buffer index leaves the caller's size unchanged.
  `tests/media/ndk-codec` builds the public NDK contracts for x86_64 and
  arm64-v8a, as both an ELF executable and a JNI library. The Windows media
  shard's `88-ndk-codec.ps1` runs all four paths against real codec backends,
  covering AVC encode/decode, Opus, raw PCM, LP64 buffer indices, callback TLS
  and callback-driven flush/restart/stop/delete. Separately,
  `tools/test_ndk_codec_contracts.py --sanitize` compiles the complete production
  engine and NDK adapter with explicit host metadata, codec and window seams;
  that portable test checks lifetime, ownership, cancellation epochs and
  malformed PCM layouts, and does not establish Windows or media-backend results.
  It also executes the actual Java callback adapter bodies over declared JNI
  seams: delayed input/output/format/error events cannot be posted after their
  epoch retires. Java enqueue holds the listener monitor before the engine
  epoch gate, preserving the public listener setter's lock order. An event
  already enqueued before flush retains Android's documented outstanding-event
  semantics. `CodecLifecycleContractTest` separately exercises the public Java
  callback flush/restart/stop/release path through Windows ART/JNI.
- **Surfaces without a compositor** (`compat/media/surface`, built into hwui):
  a SurfaceTexture's and a SurfaceView's Surface is a `QueueSurface` (frames
  stay in the process; a producer in another process, given the Surface in a
  Parcel, queues its frames through a memfd: docs/graphics.md "Surfaces in
  Parcels"). TextureView's layer is Gesher's (HardwareRenderer
  `nCreateTextureLayer`, TextureLayer's natives, RecordingCanvas
  `nDrawTextureLayer` records a drawable that draws the latest frame);
  SurfaceView draws its surface's latest frame into its hole (frameworks/base
  patch 0300, `SurfaceView.nativeGesherDrawSurface`). Each frame invalidates
  the view. The surfaces track (ADR 0056, wip/surfaces) owns child surfaces
  from now on: this path is self-contained (one registration call,
  `register_gesher_media_surfaces`; the patch; `target_sources(hwui ...)` in
  media.cmake) for it to replace; the decoders only need an ANativeWindow.
- **MediaPlayer with video** (`player/player.cc`): a video thread shows each
  frame at its time on the media clock (the audio track's position, the wall
  clock without audio), drops frames over 100 ms late, shows the first frame
  after a seek at once; MEDIA_SET_VIDEO_SIZE, `getVideoWidth/Height`,
  `setSurface`/`setDisplay`. **MediaMetadataRetriever.getFrameAtTime** and
  `getScaledFrameAtTime` decode the frame at (or the sync frame around) a time.

### Software video decoders and the Matroska/WebM extractor
Media Foundation on the CI runners decodes H.264 and MPEG-4 part 2 only; the
other codecs apps meet come from AOSP's software decoders, built for Windows
(`cmake/aosp/media_video_codecs.cmake`; source lists from their Android.bp
files, third-party warnings silenced):

| Codec | MIME | Decoder (built from) | Test clip |
|---|---|---|---|
| VP8 | `video/x-vnd.on2.vp8` | libvpx (`external/libvpx`, generic C config) | WebM (and VP8 + Vorbis) |
| VP9 | `video/x-vnd.on2.vp9` | libvpx | WebM (and VP9 + Opus) |
| AV1 | `video/av01` | libdav1d (`external/libdav1d`, C only, 8 and 16-bit templates) | MP4 |
| H.265 | `video/hevc` | libhevcdec (`external/libhevc`, SSSE3/SSE4.2 intrinsics) | MP4 |
| H.264 | `video/avc` | libavcdec (`external/libavc`; media3) | MP4 (software-only run) |
| MPEG-4 part 2 | `video/mp4v-es` | m4v_h263 (frameworks/av `media/module/codecs/m4v_h263/dec`; media3) | MP4 |
| H.263 | `video/3gpp` | m4v_h263 (media3) | 3GP, 352x288 |

- `cmake/aosp/media_codecs.cmake`: `gesher_media_extractor(mkv ...)`, AOSP's
  MatroskaExtractor with libwebm's mkvparser, libstagefright_flacdec
  (FLACDecoder.cpp, over libFLAC) and ColorUtils_ndk.cpp built in;
  `compat/media/player/extractor.cc` lists `GesherExtractorDef_mkv`. WebM's
  Vorbis and Opus tracks go to the existing audio decoders.
- `compat/media/video/soft_video.cc` (libvpx, dav1d, libhevc),
  `soft_video_avc.cc` (libavc: its `common/ivd.h` is libhevc's name too, so a
  file of its own; libavc's `ithread_*` are renamed at compile time, as
  libhevc defines the same functions), `soft_video_m4v.cc` (m4v_h263). Each
  decoder gives 8-bit I420 frames in presentation order (deeper samples
  shifted down, 4:2:2/4:4:4 chroma subsampled, 4:0:0 gray chroma):
  - libvpx: one `vpx_codec_decode` per sample, the frames it shows carry the
    sample's time; Drain/Flush decode a null buffer.
  - dav1d: `max_frame_delay` 1, the picture's `m.timestamp`; Flush is
    `dav1d_flush`.
  - libhevc and libavc: the parameter sets (`AnnexBParameterSets`) go in front
    of the first access unit (libavc: in a call of their own); header decode,
    then frame decode (as C2SoftHevcDec/C2SoftAvcDec); the decoder reorders for
    display and returns each picture's `u4_ts` marker, mapped back to its time.
    Drain/Flush: flush mode until no picture is left, then a reset (parameter
    sets sent again).
  - m4v_h263: `PVInitVideoDecoder` with the VOL header (csd-0; none for H.263),
    then `PVDecodeVopHeader`/`PVDecodeVopBody` per sample into two frame
    buffers that take turns as the reference (as C2SoftMpeg4Dec); no B-frames.
- MediaCodecList names them `c2.gesher.<vp8|vp9|av1|hevc|avc|mpeg4|h263>.decoder`.
  Their capabilities use 8x8 blocks for H.265/VP9/AV1 (MediaCodecInfo scales
  the block counts by the codec's block size against the level limits').
- Verified (VP8, VP9, AV1, H.265 and the WebM extractor): ci run 40258938663
  (commit b57bb74, every job green), both Windows runners:
  `PASS  media: MediaCodec in videoapp.apk: VP8 (libvpx) from a WebM clip (MatroskaExtractor) decoded to I420 ByteBuffers and an Image; every frame in order, each quarter's color`
  and the same for VP9 (libvpx), AV1 (libdav1d) and H.265 (libhevc, B-frames
  reordered). (An earlier write-up named ci 40244779791: that run failed, a
  media check among its failures on both runners, the SkiaGL TextureView read
  back white, so it verifies nothing.)

### Stage 2 verified: ci run 40258833980 (commit 6aff13d)
Both runners, 0 failed; e2e 0 unexpected failures; origin/phase4/integration
9e449b0 merged. `tests/apps/videoapp` (clips of 2 s at 320x240, red, lime,
blue, white for 0.5 s each, generated by `gen-media.sh`):
- `PASS  media: MediaExtractor in videoapp.apk: an MP4's H.264 and AAC tracks, csd-0/csd-1 as Annex B parameter sets, samples, sync samples and times`
- `PASS  media: MediaCodecList in videoapp.apk: the decoders this machine has (H.264 through Media Foundation, the audio decoders), their capabilities; no encoders`
- `PASS  media: MediaCodec in videoapp.apk: H.264 decoded to I420 ByteBuffers and an Image (synchronous), with a callback (asynchronous), a seek with flush; every frame in order, each quarter's color; the AAC track to PCM`
- `PASS  media: MediaCodec into a TextureView's SurfaceTexture and a SurfaceView's surface in videoapp.apk; TextureView.getBitmap`
- `PASS  media: the window shows the TextureView's and the SurfaceView's frames where they are (hwui's CPU pipeline), the TextureView red, the SurfaceView blue (read back: texture view #fe0000, surface view #0000ff, background #808080)`
- `PASS  media: MediaMetadataRetriever.getFrameAtTime in videoapp.apk: the closest frame, the previous sync frame, a scaled frame`
- `PASS  media: MediaPlayer with video in videoapp.apk: the clip's H.264 into a TextureView with its AAC audio, the video size, the frames shown, completion, A/V sync (the frame shown matches the audio position within 120 ms); VideoView plays to its end`
- `PASS  media: the same with hwui's SkiaGL pipeline (ANGLE; its frame read with glReadPixels): the TextureView red, the SurfaceView blue (read back: ... texture view #fe0000, surface view #0000ff, background #808080`
- Also every stage 1 line again, the windows-2022 sound check included (the
  gap fix: AAudio's callback thread and OpenSL ES's queue feeder are woken by
  the mixer, `Track::WaitForRoom`, instead of polling with sleeps that wake
  15.6 ms late under load and let 40 ms buffers run dry).

### Stage 2 gaps
- `INFO  media: SkiaGL window as Windows shows it (PrintWindow): #ffffff ...`:
  an Activity window on SkiaGL shows nothing to PrintWindow (the whole window
  reads white) although hwui's GL frame is right: the graphics track's path
  (docs/angle.md "An Activity's UI on GL").
- The CI images' Media Foundation has H.264 and MPEG-4 part 2 only; VP8, VP9,
  AV1 and H.265 use the software decoders and WebM the Matroska extractor.
  Stage 3 below adds scoped MediaMuxer/encoder, ImageReader output and
  video-app e2e coverage. Hardware decoding and MediaCrypto/DRM remain open;
  shared surface contracts belong to the surfaces track. The full current
  boundary is recorded in [the API inventory](media-api-inventory.md).

### Measuring playback (GESHER_PERF_TRACE)
For a protected device, set `GESHER_SURFACE_TRACE_INVALIDATION=1` before
launch to collect the same timing summaries alongside surface diagnostics.
With `GESHER_PERF_TRACE` set in the environment the device starts with
(`set GESHER_PERF_TRACE=1` before `gesher-app.cmd ...` once the device is
stopped), every process prints, every 5 s each site runs, a line to its log:

    gesher perf: <site>: <runs> in <s> s (<runs>/s), avg <ms> ms, max <ms> ms, count <n>

and a run of 100 ms or more at once, with the wall-clock time:
`gesher perf: 15:14:40.807 <site>: one run took 485.3 ms`
(`compat/posix/include/gesher/perf_trace.h`; off, a site costs a load and a
branch). The sites follow a frame and the sound from producer to screen and
speakers:

| Site | Where | count |
|---|---|---|
| `MediaCodec: decode a video sample` / `an audio sample` | the codec's worker (media process) | |
| `MediaCodec: render a frame into its Surface` | `releaseOutputBuffer(i, true)` | |
| `video frame: I420 to RGBA into the Surface's buffer`, `video frame: unlockAndPost` | render.cc | |
| `queue surface: publish a queued frame (copy)` | QueueSurface::Publish | |
| `surface forward: copy a frame into the memfd`, `surface forward: frame transaction round trip` | a Surface read from a Parcel (producer process) | |
| `surface sink: ... a forwarded frame` | its consumer's endpoint | |
| `SurfaceTexture: latch a frame` | updateTexImage with a new frame | frames never latched |
| `EGL child surface: glReadPixels of a frame`, `unlockAndPost a frame`, `read back and post a frame`, `60 Hz pacing wait` | eglSwapBuffers of a window surface on a SurfaceView's or SurfaceTexture's surface | pacing: ms late |
| `EGL: ANGLE's eglSwapBuffers(WithDamage...)` | ANGLE's swap of an app's surface | |
| `SurfaceControl: compose, read back and post a frame` | ASurfaceTransaction composition | |
| `GPU keep-alive: a clear and flush between frames` | the GPU given work in a gap between frames read back (`compat/bionic/gpu_keepalive.h`) | |
| `SurfaceView: draw its frame into the window` | the window's frame (hwui) | frames never shown |
| `AAudio: output data callback` | an AAudio stream's callback | engine underruns |
| `audio engine: WASAPI refill` | each refill of the device's buffer | refills that found it empty (a gap) |

Gecko's own counts come from the page: `video.getVideoPlaybackQuality()`
(total and dropped frames) and `mozPaintedFrames` / `mozPresentedFrames`.

### Firefox video (measured 2026-11-20)
Firefox 160 (GeckoView) on an Intel UHD Graphics 770 (driver 32.0.101.6556,
Windows Server 2025), a local page playing the FSF's "Escape to Freedom"
(720p, 25 fps; WebM VP8/Vorbis and MP4 H.264/AAC, the files gnu.org's front
page plays) and Big Buck Bunny (720p VP9, 60 fps), 40 to 65 s each with
`GESHER_PERF_TRACE=1`, and gnu.org itself:

- **"no decoder found for audio/vorbis"**: Gecko decodes Vorbis, Opus, FLAC,
  MP3, VP8 and VP9 with its own FFmpeg (FFVPX, libmozavcodec.so), which it
  finds next to libmozglue.so through `dladdr`. Gesher's `dladdr` named a
  library by its bare name, so FFVPX never loaded and WebM had no audio
  decoder at all; `dladdr` and `dl_iterate_phdr` now give the file's path
  (docs/native-libs.md). Android's codec list was not the gap: Gecko leaves
  Vorbis and Opus to FFVPX by design, and Gesher's MediaCodec already has a
  decoding Vorbis decoder (Tremolo, `c2.gesher.vorbis.decoder`).
- **Black video with the time running** (MP4): MediaCodec renders H.264
  into a GeckoSurface, a SurfaceTexture whose frames Firefox's compositor
  samples as an external texture, and `updateTexImage` latched nothing into
  it; it now binds each frame (docs/graphics.md, "SurfaceTexture in OpenGL
  ES").
- **Stutter and freezes**: measured along the frame's path (the table).
  The compositor's swaps waited for the vertical blank of a swap chain nobody
  sees and its 60 Hz pacing overslept (docs/graphics.md, "EGL/GLES into
  it"); a forwarded frame's consumer mapped and unmapped the producer's memfd
  for every frame (docs/graphics.md, "Surfaces in Parcels"); the video
  decoders' I420 to RGBA ran per pixel (now per pair, with AVX2,
  `compat/media/video/yuv_rgba.h`); and on this GPU each frame read back
  after a gap of more than about 30 ms waited about half a second for the GPU,
  up to once a second: a 25 fps video froze for half a second 5 to 24 times
  a minute. A plain Direct3D 11 program over ANGLE does the same without
  Gesher or Firefox (a 1280x720 frame drawn, read back and paced on a timer:
  at 5, 10, 15, 20 and 25 frames a second 24 to 57 waits of 488 to 520 ms a
  minute, at 30, 40, 50 and 60 none; the waits move into `glFinish` when it
  comes first, so the GPU itself does not finish sooner); the GPU keep-alive
  (`compat/bionic/gpu_keepalive.h`) ends them.
- **Sound**: no AAudio engine underrun and no WASAPI refill that found the
  device's buffer empty in any of these runs but one (one underrun in a
  42 s VP9 run), and once playing the page's `currentTime` (Gecko's clock
  follows the sound) moved with the wall clock to within 0.2 s at every 1 s
  report; the choppy sound was not reproduced here.

Before: the runs before each change (all with the Vorbis and SurfaceTexture
fixes, without which the videos did not play); after: this branch.

| | before | after |
|---|---|---|
| compositor frames a second, 60 fps VP9 | 28.5 (painted 48%, 15 dropped in 62 s) | 54.9 (painted 94%, none dropped) |
| half-second freezes, 25 fps WebM / MP4 | 5 to 17 / 7 to 24 a minute | none in 44 s / 61 s |
| frames painted, 25 fps WebM / MP4 | 86 to 98% / 83 to 96% | 99% / 100% |
| 60 Hz pacing waits, ms late | 560 to 1000 every 5 s | 0 to 18 in a whole run |
| consumer of a forwarded frame (map + post, then post) | 1.7 to 2.2 ms | 0.2 to 0.6 ms |
| forwarded frame's transaction round trip | 4.7 to 6.2 ms | 2.1 to 3.7 ms |
| `MediaCodec` render of a frame into its Surface | 9.8 to 13.6 ms | 4.1 to 5.5 ms |
| GPU keep-alive | | 63 a second, 0.13 to 0.18 ms each |

The keep-alive ran only in the GPU process (the one reading frames back), 54
to 74 times a second during the 25 fps videos. Opera (gnu.org) still renders.
`GESHER_GPU_KEEPALIVE=0` turns the keep-alive off, to compare on another
machine.

Still open: GeckoView's `getSurfaceAllocator` once timed out ("No video with
supported format"); not reproduced in these runs. It waits for the GPU
process's service in 100 ms polls, and Gesher's `bindService` starts a
service's process synchronously inside the binder call; whether that held it
up is not established.

## Recording (stage 3, media3, ADR 0059)

| Piece | Where |
|---|---|
| The capture engine: the actual default WASAPI capture endpoint, with initialization/start errors and terminal device-loss propagation; synthetic sources exist only in an isolated test build | `compat/media/audio/capture.{h,cc}`, `capture_wasapi.cc` |
| AudioRecord's natives (setup refused without RECORD_AUDIO; reads, markers, periods, timestamps, the routed input) | `compat/media/jni/audio_record_jni.cc`; the permission: `AudioService.recordAudioAllowed` |
| OP_RECORD_AUDIO from each recorder start to its stop, failure or release: denied starts, muted (silent) capture while the op is not allowed (docs/appops.md "Microphone") | `compat/media/audio/record_op.{h,cc}`, the access gate in `capture.{h,cc}`; the policy: `RecordingAppOp` |
| The input device in AudioManager.getDevices (AUDIO_DEVICE_IN_BUILTIN_MIC, id 3) when there is one | `audio_system_jni.cc` |
| AAudio input streams, OpenSL ES audio recorders | `compat/media/ndk/aaudio.cc`, `opensles.cc` |
| Encoders: H.264 and AAC through Media Foundation's encoder MFTs, Opus through libopus, libavc's H.264 encoder where Media Foundation has none (`GESHER_VIDEO_ENCODERS=soft`) | `compat/media/encode` |
| MediaCodec encoders (ByteBuffers, Images, createInputSurface), MediaCodecList's encoders; decoders into an ImageReader's Surface | `compat/media/jni/media_codec_jni.cc`; input surfaces: `compat/media/video/input_surface.cc` (built into hwui) |
| Persistent input Surfaces reused by successive MediaCodec and MediaRecorder consumers, with one active consumer lease | `jni/persistent_input_surface.{h,cc}`, `video/input_surface.{h,cc}` |
| Container writers: MPEG-4/3GPP, WebM (libwebm's mkvmuxer), Ogg Opus, AAC ADTS; MediaMuxer | `compat/media/mux`, `jni/media_muxer_jni.cc` |
| MediaRecorder: audio, video from its Surface (Canvas, a Camera2 session) | `compat/media/record`, `jni/media_recorder_jni.cc` |

`media_probe capture out.wav` records 2 s from the actual capture endpoint.
An unavailable endpoint fails initialization; removing it ends capture with an
error. Ordinary builds reject `GESHER_AUDIO_SOURCE` overrides. WAV, null and
loopback fixtures require the separately named capture-test binaries built with
`GESHER_CAPTURE_TEST_SOURCES=ON`; these are excluded from release installers.
See [capture failure contracts](capture-failure-contracts.md) for API mappings,
source evidence and validation boundaries.

The [recorder contracts](media-recorder-contracts.md) pin lifecycle/error behavior,
requested codec handling, complete-container size admission, callback ordering
and the exact boundaries of host and Windows validation.

`MediaCodec.createPersistentInputSurface()` creates a producer whose lifetime is
independent of a particular encoder. A configured video codec attaches it through
`setInputSurface`; a recorder stores it before `prepare`, then acquires its
exclusive consumer lease while preparing. The recorder's `getSurface` is
unavailable when persistent input was configured. Stop, reset and release quiesce
the retiring consumer's callbacks while keeping the persistent producer usable
by its successor. The application owns the final `Surface.release()`.
Frames before codec start or after input EOS are rejected before I420 allocation
and conversion. This does not change accepted pixels, timestamps, queue bounds or
encoder selection. See the [persistent input contract and measurements](research/persistent-input-surface-2026-11-22.md)
for exact scope, ownership, errors, host evidence and pending Windows acceptance.

`MediaRecorder.setNextOutputFile` now queues one caller-selected writable,
seekable MP4 descriptor. At the size limit the writer finalizes the current
file and reuses its track/CSD metadata and sample-table capacity for the next
file, while the actual capture, encoder and input Surface remain connected.
Each new video file begins at a real key frame; 802/803/801 callbacks are ordered
across audio/video workers, and unused descriptors retire on stop/reset/error.
See the [rollover contract and allocation evidence](research/recorder-rollover-2026-11-22.md)
for pinned Android behavior, error distinctions, source-based measurements and
the required public EGL/Recorder/decoder Windows gate. Host tests and Java/DEX
compilation do not establish that Windows runtime gate.

## Status and next steps

- Native OpenSL full ci **40477536464** is GREEN at **e5693412**, attempt1:
  all28 jobs=22 success/six skipped, both Windows whole0 and16 test76 PASS
  each. Both ABI standalone ELF callers now pass the same actual UUID/
  typed-query/negotiation/PCM/permission contracts as JNI/APKs; all12
  contexts per runner require actual callback calls1/TLS valid/caller TLS
  unchanged,60 semantic rows and48 volume results. Pure functional backend
  OBJECT targets link into both hosts; JNI retains the real manifest gate
  and native without identity denies11/no object. Actual package23 and
  both ten-app/four-transport/association/shortcut e2e0 logs were read.
  The original lossless AAudio/format/env/time/fresh-exit gates also pass.
  Source is frozen with docs-only successors. Configuration/effects/device
  policy and native-child recording identity remain open; separate AAudio
  MMAP/notice source in test78 is unverified and excluded from this run.

- Corrected OpenSL full ci **40476766790** is GREEN at
  **d10bea3a98bb8dfe76972209b6aff5df4fed58ec**, attempt1:22 success/six
  skipped, both Windows whole0 and14 test76 PASS each. Both ABIs pass core
  JNI and real manifest-allowed/denied single/device APKs, all50 semantic
  rows and40 volume results per runner. All53 UUID pointer objects/pinned
  values, copied-ID capability negotiation and typed queries pass; bare
  core returns real0x0B denial, and APK grants/denials are independent.
  Actual ARM raw64936→signed16 -600 and all -600/-32768/-1/0 round trips
  pass. Only34 exact IID verification objects are added;136 old media
  export entries remain. Both actual package23 and required ten-app/four-
  transport e2e0 logs were read. Original format10/media3-38/env67/time68/
  freshExit70 gates pass. The lossless AAudio gate retains44100 original
  750/1250Hz frames with capacity44100/lost0/xruns0; the controlled small
  rings lose5613/5537 frames versus configured0 with actual counter proof.
  The old1153.3Hz cause remains unproved. This source is frozen with
  docs-only successors and contains integration db84749b/freshExit30deb.
  Separate native-backend/TLS/callback source e5693412/full40477536464 is
  independently accepted above; no effects/3D or full OpenSL contract follows.

- OpenSL full ci **40470959941** is RED at
  **2b343aa7cc25d441d36bcbc1b88ab2e7e827fa88**, with accepted integration
  db84749b/fresh exit-status30deb08c merged:20 success/six skipped/two failed.
  Both Windows jobs fail exactly6 test76 cases: core recording-grant
  expectations (actual bare-core denial) and all five ARM signed16 volume
  cases. Actual data/query/negotiation and both APK permission variants pass;
  package23 and both ten-app/four-transport e2e0 pass. No OpenSL acceptance
  follows. Corrected source requires the existing0x0B/no-identity denial
  and normalizes the volume boundary explicitly, with actual raw/value/
  permission diagnostics and valid signed16 edges. The corrected CI is green above.
  AAudio's original750/1250Hz,44100-frame lossless gate passes in both modes
  and runners with actual lost0/xruns0; the controlled small rings lose
  frames while configured rings retain all. The old1153.3Hz cause remains
  unproved. Details and exact job ids are in the Media4 brief.

- Media4's format-only source below stays frozen on
  `wip/media4-format-verified` at docs-only ba3c1c2d. The separate78ee5e12
  AAudio fixture correction is now verified in40476766790 above, preserving
  the old frequency/frame gates and adding real capacity/loss/xrun proof.
  All broader [media4](handoff/tracks/media4.md) contracts stay open.

- Corrected Media4 full ci **40459815375** is GREEN at
  **c5962291855b13ebd0d21fcf72981db973ad9e72**, after merging current
  integration 53898b51's docs and source correction 73c20d70 below. Main
  122041490613 passes the early bridge compile, both host executable links
  and 203 assembly boundaries/zero problems; media 122043516317 passes the
  two-ABI NDK/ELF/APK builds. Package 122048294220 passes all 23 actual
  install/runtime/window/input/uninstall checks. All 28 jobs are read:
  22 success/six skipped, attempt 1 without retries. Windows 122048294283
  (2022) / 122048294275 (2025) each finish `0 test(s) failed`, with ten
  test71 PASS lines: two ABIs in core ART JNI, standalone ELF and
  single/device APK modes plus both device shutdowns. All eight semantic
  parts per context were read: 21 real functions, 152 pointer data objects,
  pinned values, typed/FPU/LP64 calls, ownership, errors, clear, debug text
  and 128 lifetime cycles. This closes 143 historical baseline entries
  (21 functions/122 data); 30 additional pinned data objects are verified
  without extending the old list. Each ABI now reports libmediandk
  276 checked/133 missing; 170 old media entries remain including OpenSL
  and AAudio. All 37 media3, 12 part-1 device, 18 AOT3, 11 Exec3, env67 and
  time68 checks pass per runner. E2e 122048949119 / 122048949121 each pass
  all ten required apps, four transport fixtures, association/shortcut and
  `0 unexpected failures`; actual package/e2e logs were read. Source stays
  frozen c596 with docs-only successors. It predates the coordinator's
  separately verified Java exit-status freshness fix; coherent combined
  integration CI remains required. All other Media4 contracts stay open.

- Media4's first NDK format slice has RED full ci **40456299720** at
  **92e914238cc8655aef472887ad9f494eec5c8a97**, after current integration
  808ea746. ADR 0064 uses the actual AOSP format backend through 21
  System V entries and 152 pointer data objects in both app/native process
  hosts. Test71 builds/runs both ABI libraries, standalone ELF and APK modes
  in CI only. Media job 122033620469 passes its actual NDK/Java/APK builds
  for both ABIs. Main build 122030308024 fails on the bridge header's missing
  int32_t/int64_t definitions; the correction adds cstdint before the AOSP
  header and an early CI object compile. Windows/package/e2e did not run.
  This is guest compilation evidence, not host/runtime acceptance;
  all remaining contracts are in [media4](handoff/tracks/media4.md).

- Full ci **40448521754** is GREEN at
  **dd06d296e35ffd47fcecba9d0b88559360163500** after merging current
  integration 7694f18 (docs only above the verified clock/width code).
  Root independently reviewed the corrected local HTTP/SNI fixtures,
  including the isolated SNI listener and selected-certificate controls.
  Build 122005463021, framework 122005528851, media 122008335904 and
  boot-image 122008335978 pass; their actual logs were read. Package
  122008646942 passes all 23 installed-runtime/window/input/uninstall
  checks. E2e 122009257652 (2022) / 122009257798 (2025) each pass four
  transport fixtures, all ten apps, association/shortcut launch and
  `0 unexpected failures`. All 28 conclusions were read: **22 success,
  six skipped**, attempt 1 without retries. Windows **122008646975** (2022,
  27m39s) / **122008646925** (2025, 29m23s) each end `0 test(s) failed`,
  with **37 media3, 12 part-1 device, 18 AOT3, 11 Exec3, 57 shell**,
  live-environ67 and monotonic/deadline-clock68 checks passing. Both actual
  logs prove distinct named SNI certificates, missing/wrong-SNI hostname
  rejection, four certificate negatives, HTTP200, NetApp single/device,
  preserved public Google HTTPS204/TLS1.3 and bounded cleanup. Camera
  recording accepts/encodes/muxes **61/61** frames in the single processes,
  **58/59** on the 2022/2025 devices, with zero rejects, queue drops or
  encoder failures; original independent 30-frame/picture, onClosed,
  permissions and 1,000 cancel/flush-race gates pass. Original startup gates
  pass unchanged: interpreter **482/508 ms**, JIT **352/374** (2022);
  interpreter **617/655**, JIT **474/503** (2025). Freeze dd06d296; later
  branch commits change docs only. The coordinator alone merges it.
  Previous failed sources remain red; physical capture, remaining NDK
  exports, broader sessions/recorders/containers, MF-positive/hardware and
  protected-media contracts remain in [media4](handoff/tracks/media4.md).

- Prepared source 8364829 (HTTP/SNI implementation 4032be6a and reviewed
  listener isolation 8364829) combines the
  verified clock/width integration 8922a3e, latest integration docs 46c9cc1,
  immutable reviewed live-environ prerequisite 76b8d5c and exact NetApp
  local-HTTPS slice d50f6e7b. The new test-only fixture replaces the two
  remaining unstable public HTTP200/virtual-host endpoints with a valid
  local HTTPS body and two distinct virtual-host certificates on one
  SNI listener; HTTP200 uses a separate default listener so it cannot
  supply the missing-SNI control's empty-name evidence. Public DNS, Google
  HTTPS204 and Google TLS1.3/SNI/hostname
  checks remain byte-identical. Missing/unknown SNI must select the default
  certificate and fail real HTTPS endpoint identification; server names
  and exact selected thumbprints are mandatory. Pinned Conscrypt ignores
  an empty server-name list, so the missing-SNI client uses an unmatched
  numeric peer identity over an already-connected loopback socket. No
  production trust behavior, timeout or media assertion changes. Only
  PowerShell syntax, source comparisons and isolated-index patch/hash checks
  passed locally; no native/C#/Java compile, certificate/TLS fixture or JVM
  ran. Root source review passed before the full run was dispatched; this
  source now has the exact combined full-run proof above. This is combined
  clock/GC-guard and media evidence, not individual patch FPS attribution
  or an optimization of KernelPreparation. The earlier failed source below
  remains red and is not rerun or reclassified.

### media3 (stage 3) — earlier failed-source evidence, 2026-10-27

- **Combined CI 40438975894 is complete RED at
  0148698211cb5cf2e7d2d5813f4d04f8756f4bdb:** all 28 job conclusions are
  read, **21 success, six skipped, one failed**. Its
  integration **2f8ed7a481e26405f02bdd334d9e05512a0c3129** (docs-only above
  630c20c; coordinator's full 40432541082 at 42cc1c0) is merged.
  Source **06dbe8f** adds the coordinator-approved, three-file test slice
  from frozen Web3 2755f21 / original ec111f78: real local expired,
  wrong-host, self-signed and untrusted-root certificates replace only the
  four external negative endpoints for this invocation. Existing positive
  internet DNS/HTTPS/TLS1.3/SNI and all app tests are unchanged. Rejection
  now requires a certificate cause or SSLPeerUnverifiedException; TCP
  timeout/refusal and unrelated handshake errors fail. Existing bounded
  TlsServer is byte-identical to the baseline; no runtime or workflow
  change is imported, and Web3's separate full CI is not accepted as proof.
  Patch SHA256 c9c8da5caa8b082432b90ef0bae81445d7d9ee3458e0cadd4314a8374e1ea4f3
  and all three result hashes match the source audit. eba9bbf also removes
  duplicate whole GC timing groups by full native timestamp/pid/tid header,
  preserving repeated phase rows and the 64-group/4,096-row bounds. Only
  source/hash checks, PowerShell parsing and a lightweight synthetic log
  publication check run locally. Full combined CI still has to pass before
  this is mergeable; no failed case is waived and no rerun is dispatched.
  Main **121974443338** succeeds in 3m53s, compiling time_utils.cc, heap.cc
  and the generated production-block regression and linking its executable,
  dalvikvm and oatdump; both generated block hashes match the earlier
  candidate. Framework **121974486318** passes in 6m16s with services-tests.dex.
  Boot image **121976602153** passes in 31s; media **121976602155** passes
  in 1m28s, including all unchanged media generators, both NDK test libraries
  and all three APKs. Package **121979755592** passes actual installed
  oatdump, image/fonts, install/dexopt, shortcuts/association, Win32 window
  and click/key/WM_CHAR/wheel/resize input, and full uninstall cleanup.
  E2e **121980276382** (2022) / **121980276374** (2025) each pass four
  transport fixtures, all ten apps including Just Player/TIC-80/Puzzles,
  association and shortcut launch, and `0 unexpected failures`.
- Windows **121979755616** (2022) ends `0 test(s) failed`; Windows
  **121979755620** (2025) ends `5 test(s) failed`, all net: example.com's
  positive HTTPS GET throws FileNotFoundException, badssl.com's positive
  virtual-host HTTPS test times out connecting after 15 seconds, the net
  aggregate fails, and NetApp single/device each miss `200 Example Domain`
  after the same FileNotFoundException. The log does not print the HTTP
  status, so none is inferred. Google HTTPS 204 and real internet TLS1.3
  with SNI/hostname verification pass on both runners. All four local
  negative cases pass on both, with actual CertificateExpiredException,
  hostname SSLPeerUnverifiedException and two trust-anchor failures. All
  four server stops, root-removal/disposal paths and negative completion
  are printed on each runner. Further network-test work is coordinated
  separately; this source remains RED, without a third retry or full-green
  freeze. It predates the coordinator's separately verified clock/width
  integration 8922a3e (40434741055); that does not change this run's proof.
- Actual runtime checks in 40438975894: **37 media3 and 12 part-1 device
  PASS per runner**, plus all 18 AOT3 and 11 Exec3 checks. Camera single
  process has 61 accepted/encoded/muxed frames on each; device has **58/60**
  (2022/2025), zero rejects, queue drops or encoder failures, and the
  independent decoded **30+ ordered-frame/picture** gate passes in all modes.
  All original two-second, tone, duration, permission, onClosed, daemon
  health and actual ART 1,000-race assertions pass unchanged. Original boot
  criteria pass: interpreter 557/584 ms and JIT 416/437 (2022), interpreter
  389/413 and JIT 303/333 (2025). There are two unique logged app GC groups
  on each runner: KernelPreparation/CompactionPause 217,659/221,848 us
  (2022) and 162,400/165,487 us (2025). These are logged groups, not total
  process counters. One slow array entry per runner is 122,967/61,723 us,
  with bodies 10/6 us; no global ThreadCpuNanoTime unimplemented warnings.
  No single-patch FPS or mremap-optimization claim follows.
- Candidate source **e8b37b9296e16cfa605b9b2f963bf4d234c17208**, full CI
  **40430522654**, has actual **37 media3 PASS on both Windows runners**.
  Attempt 1 has 28 conclusions: **21 success, six skipped, one failed**.
  Windows **121949711710** (2022) ends `0 test(s) failed`. Windows
  **121949711715** (2025) ends `2 test(s) failed`, only a 15-second TCP
  connect timeout to self-signed.badssl.com and its aggregate net check.
  A connection timeout does not establish certificate rejection.
- The owner explicitly permitted one failed-jobs retry for that external
  transport failure, preserving the same run and source. **Attempt 2**
  reruns only Windows 2025 (**121960874112**); the successful jobs are
  retained. Its 28 conclusions remain **21 success, six skipped, one failed**,
  with `2 test(s) failed`: a 15-second TCP connect timeout to
  wrong.host.badssl.com and its aggregate net check. This time self-signed
  was actually rejected with CertPathValidatorException. The echoed child
  `FAIL HTTPS` line is not an additional counted failure. Both attempts and
  their logs are preserved. There is no third retry or full-green claim.
  The source is evidence for the scoped runtime correction, not yet a
  mergeable full-suite candidate; latest verified integration must still
  be merged and the combined source must pass a new full CI.
- Both original camera gates pass in attempt 1, and again on the rerun's
  Windows 2025: single process has **61 accepted/encoded/muxed frames**;
  the Gesher device has **57**, with zero queue drops, rejected frames or
  encode failures. The independent decoded **30+ frames, ordered picture**
  check passes in every mode. Original two-second capture, picture, tone,
  duration and permission assertions are unchanged. The actual ART
  1,000-round cancel/flush regression, exactly-once onClosed before callback
  thread shutdown, and absence of uncaught app/daemon exceptions all pass.
  Original boot criteria pass: attempt 1 interpreter 480/511 ms and JIT
  352/383 (2022), interpreter 523/548 and JIT 388/402 (2025); attempt 2
  interpreter 534/559 and JIT 389/416 (2025).
- The candidate imports the coordinator's exact ART0572 CPU-clock patch
  (SHA256 2a643cad9529c1f92673917dcf756ee18a680f981d2f9fbbde18dbd0c9493db4)
  and ART0593's single positive-current-CPU guard. The guard preserves the
  observed allocation estimate when current mean CPU duration is zero,
  avoiding 0/0-to-size_t; finite scaling and unknown-next behavior retain
  their existing policy. A CI-only executable generated from the actual
  patched Heap::GrowForUtilization arithmetic block passes seven finite,
  zero and unknown cases on both runners and again in attempt 2. Pristine
  and patched guard probes provide a negative control without executing
  undefined NaN conversion. This tests the production block, not a full
  Heap object. It adds one check: **37 expected, all original 36 retained**.
  Only source application/generation and parsers run locally.
- Corrected timing analysis deduplicates the device's streamed stdout and
  app-log copies. Attempt 1 has **two unique logged app GC collections per
  runner**, not four; these are logged events, not a total GC counter.
  KernelPreparation totals 203,718 us / CompactionPause 207,260 us (2022),
  and 190,849 / 194,356 us (2025), about 0.1 s per collection. One slow
  camera SetArrayRegion entry of 139,457 us is logged on 2022; none on 2025.
  No global ThreadCpuNanoTime unimplemented warning remains. This supports
  the combined clock/guard correction; it does not isolate either patch's
  FPS effect. KernelPreparation itself is not optimized: no mremap,
  collector selection, scheduling or threshold-policy change is included.
  ART and steady/QPC camera clock domains remain separate. Native3 owns
  NanoTime monotonicity and malloc-pressure accounting as separate gaps.
- Build **121946800449** compiles time_utils.cc, heap.cc and the generated
  regression with -Werror and links fixture/dalvikvm/oatdump. Generated
  block hashes are ce306488dc797f2750a92924cc4baa6e8b8dc9760304cbc1dd348fa55fd4c4d3
  (patched) and 02b4ad9fa75e8a2394928564bbfa1a7aaf36c034f6c48efd859e6c5ce2a34511
  (pristine). Framework **121946958910** passes javac/services dex; media
  **121949272899** installs ffmpeg through the bounded canonical route and
  builds all three APKs. Package **121949711691** passes actual installed
  oatdump, image/fonts, window/input, install/dexopt, association/shortcuts
  and full uninstall cleanup. E2e **121950424518** (2022) / **121950424399**
  (2025) each pass four transport fixtures, all ten apps (Just Player,
  TIC-80 and Puzzles required), association/shortcut and
  `0 unexpected failures`. These successful jobs were retained by attempt 2.

#### Earlier runs and repairs

Local fixture results in this history predate the owner's CI-only rule.
- Full diagnostic **40425000165**, source
  **487c5e54917a4b4747d1852312fe7d7c5e862cb5**, is complete. All 28 job
  conclusions are read: **21 success, six skipped, one failed**. Windows
  **121931002560** (2025) has `0 test(s) failed` and all 36 media3 PASS,
  including device camera (34 source callbacks). Windows **121931002372**
  (2022) has `3 test(s) failed`: device camera (14 encoded/decoded frames,
  15 started / 14 completed callbacks) and two net checks after a 15-second
  TCP connection timeout to self-signed.badssl.com. This is not a TLS trust
  rejection or a green full source. Both original boot gates pass (2022
  interpreter 576/615 and JIT 478/452 ms; 2025 618/642 and 475/486 ms).
  All race/onClosed/RECORD_AUDIO checks pass. Package **121931002529**
  passes actual installed oatdump, window/input and full uninstall cleanup.
  E2e **121932494938** (2022) / **121932494905** (2025) each pass all four
  transport fixtures, ten apps including Just Player/TIC-80/Puzzles,
  association/shortcut launch and `0 unexpected failures`.
- Existing ART TimingLogger data now identifies **KernelPreparation** as
  the dominant part of CompactionPause. For 22 retained app collections,
  2022 pid 2784 has 5,386,514 us KernelPreparation / 5,423,036 us compaction
  (99.33%), median 251,506 us, range 152,832..280,639 us. 2025 pid 5472 has
  2,337,774 / 2,372,928 us (98.52%), median 106,134 us, range 92,447..121,248 us.
  The 4,096-row publication bound clips later collections; these are not
  whole-process totals. No mremap, collector selection or scheduling change
  is made from this observation. ART NanoTime markers and steady/QPC
  camera clocks are separate domains; overlap analysis uses ART markers only.
- Full diagnostic CI **40416959340** at **fe137c83667bf927d3ec331dc10a30ac2b8ef866**
  includes verified integration 94ccde1 (AOT cloud/Exec3 and the independently
  verified camera ownership/race correction). All 28 job conclusions are
  read: 20 success, six skipped, two Windows failures. Windows **121913530707**
  (2022) / **121913530700** (2025) each end `1 test(s) failed`, only the
  device camera throughput gate: **24/17 encoded and independently decoded
  frames**, versus 61 each in single process. There are 25/18 source callbacks
  and one terminal post-stop buffer loss per runner. Every accepted frame is
  encoded/muxed, with no queue drops/encode failures. Each runner has 35
  media3 PASS lines, including the actual ART 1,000-race regression and every
  exactly-once onClosed check. Original boot criteria pass: interpreter
  577/599 and JIT 448/443 ms (2022), interpreter 613/657 and JIT 516/476 ms
  (2025). This source is not mergeable.
- **New measured mechanism:** all 13/9 slow SetArrayRegion calls begin in
  state 92 with SuspendRequest set; barrier/flip/checkpoint observations are
  zero. SOA entry totals **1,632,879/1,552,299 us**, bodies 9..55 us, CPU zero.
  Recorded ThreadFlip intervals overlap **1,498,407/1,389,508 us** of those
  entries; the 64-event cap exhausts before all later collections. Real GC
  lines show Background young/full CMC collections with roughly 100..200 ms
  pauses even at about 2 MB live / 25 MB total. CMC's FlipCallback invokes
  CompactionPause inside FlipThreadRoots, accounting for the active suspend
  request. Resume tails are only tens of microseconds. This identifies GC
  suspension, but does not yet identify KernelPreparation or another phase
  within CompactionPause as the expensive operation.
- Source follow-up discovered from the baseline: its Windows
  global ThreadCpuNanoTime returns UINT64_MAX. GarbageCollector::Run
  subtracts two such values, recording zero CPU duration; an already-run
  collector therefore has zero mean CPU time. Heap::GrowForUtilization can
  then divide next/current mean CPU times as 0/0 and convert the resulting
  NaN to size_t when estimating the next concurrent-GC threshold. The
  coordinator owns the clock correction; a source-only guard proposal
  retains the observed allocation estimate when the current mean is zero.
  The guard and clock correction are now in the candidate above with actual
  production-block and camera PASS evidence. Full-suite verification is
  still blocked by the external TCP timeouts; no mremap change is included.
- Compilation/publication in 40416959340: main **121901592754** succeeds in
  3m39s, compiling both changed ART objects with -Werror and linking dalvikvm /
  oatdump; framework **121909747843** succeeds (javac no errors, service dex
  generated). Media **121913106190** succeeds in 1m5s; ffmpeg already exists
  and all three unchanged generators/APKs run. Package **121913530737**
  passes actual installed oatdump, image/fonts, install/dexopt,
  shortcut/association, window/input and complete uninstall cleanup. E2e
  **121914371093** (2022) / **121914371153** (2025) each pass four transport
  fixtures, all ten apps including Just Player/TIC-80/Puzzles,
  association/shortcut launch and `0 unexpected failures`.
- Full runtime CI **40402212195** at
  **6c76a9035f0f479f30fc025fc7d8b5c479cc8995**, still including integration
  117629e and the original 36-check/recording/boot gates. Media
  **121853665655** passes in 52 seconds: ffmpeg was absent, canonical HTTPS
  preparation actually downloaded 62.8 MB in three seconds, installed the
  same 6.1.1-3ubuntu5 version, ran all three unchanged generators and built
  all three APKs. Package **121854114264** passes installed oatdump,
  window/input and full uninstall cleanup. Windows **121854138856** (2022)
  / **121854139106** (2025) each have 35 media3 PASS lines and exactly
  `1 test(s) failed`, the device camera gate: 16/17 encoded/decoded frames
  versus 61 each in single process. Every accepted frame is encoded/muxed,
  with zero queue drops/encode loss. The new actual ART 1,000-race check
  passes on both runners; all four terminal onClosed checks pass. All 28
  job conclusions are read (20 success, six skipped, two failed). E2e **121855091568**
  (2022) / **121855091598** (2025) each pass four transport fixtures, all ten
  apps including Just Player/TIC-80/Puzzles, association/shortcut launch and
  `0 unexpected failures`. Boot profile-vs-speed still passes unchanged:
  2022 JIT 474/449 ms, 2025 511/489 ms. The full source is not mergeable.
- The internal array diagnostic isolates the delay in **SOA entry**:
  2022 camera tid 6612 has eight slow SetArrayRegion calls, entry total
  1,676,933 us, range 179,406..241,853 us; their bodies take 15..19 us and
  CPU totals zero. One ReleaseArrayElements entry takes 214,651 us (body
  2 us). 2025 tid 6920 has nine slow SetArrayRegion calls, entry total
  1,526,758 us, range 156,994..186,583 us; bodies 16..19 us, CPU zero.
  MF work totals only 306/302 ms. This proves entry waiting, not memcpy or
  exit work; it does not yet distinguish suspend request, barrier or flip.
- The follow-up tested in 40416959340 extends 0591 with initial thread state and atomic
  ReadFlag observations; 0592 observes SuspendAll-to-ResumeAll causes and
  ThreadFlip resume/tail intervals. Logs occur after ART locks are released,
  with env opt-in, at most 64 pause events over 20 ms and the existing
  bounded camera-array records. GC/suspend lines already emitted by the
  app are retained by 59-media3 instead of silently filtered. No scheduling
  or suspension state is changed. Apply/source/PowerShell checks pass;
  C++ compilation and native/Java fixtures are CI-only under the owner's
  local-load rule (integration f520fd1). Their compile/runtime proof is now
  40416959340 above; the device throughput gate remains open.
- Diagnostic full CI **40398992353** at
  **64cf512f5334829c189cd1e3a9c2d4438bd9b70c**, including verified integration
  117629e (Native3 Unicode/Process), the 1,000-race camera repair, ART phase
  diagnostics and traced/bounded media preparation. Expected media3 count
  is 36; all original recording and boot criteria remain in force. Media
  **121842567795** fails before runtime: ffmpeg is absent; apt update takes
  17 seconds, then installing 87 packages/62.8 MB from
  azure.archive.ubuntu.com times out at 120 seconds (exit 124), after the
  last reported libcodec2-1.2 8,998 kB acquisition. No version/generator runs.
  This identifies the blocked preparation command; no camera diagnosis is
  inferred from it. The follow-up uses canonical Ubuntu HTTPS mirror lists
  on this disposable runner, retaining its suites, components, Ubuntu keys
  and APT signature/hash validation. Install gets 240 seconds for the fresh
  dependency set; all command and global ten-minute bounds remain explicit.
  YAML/Bash syntax and present/missing/failing-tool control-flow fixtures
  passed locally before the CI-only local-load rule. Runtime/package/e2e and
  the new 36-check set were unverified at that checkpoint; 40402212195 above
  subsequently runs them and retains the device camera failure.
- Diagnostic CI **40395297550** at **786668275aa0846bf1952f5d8ff49d2124d1427d**:
  atomic request-selection repair, 1,000-race regression and the approved
  ART array entry/decode/body/exit diagnostic compile successfully (main
  **121826632633**, framework **121826759951**); actual jni_internal.cc is
  compiled and dalvikvm/oatdump link. Media **121829207075** times out in
  generation after ten minutes, before any executed ffmpeg-version output.
  Of 26 instantiated jobs, 16 succeed, nine skip and only media fails;
  runtime/package/e2e do not run, so there is no new JNI or acceptance proof.
  The Ubuntu image matches the previous fast successful media job. The
  exact blocked command is unknown; the run printed the script, not shell
  execution. Preparation now traces commands and bounds apt locks, apt
  operations, ffmpeg version and each unchanged generator separately,
  with a process/wait-channel snapshot on failure. YAML/Bash syntax and
  successful, missing-tool and failing-version control-flow fixtures pass
  locally; the failure fixture retains exit 42 and runs no generators.
  Expected media3 count remains 36, with all recording, picture, permission
  and boot-timing gates unchanged. The following 40398992353 exposes the apt
  command timeout, then 40402212195 supplies the actual runtime results.
- Prepared after source 6293a20 (not part of CI 40386129131): request
  availability, selection and frame numbering now share one mLock section.
  Previously cancelRequest/flush could clear mRepeating between the two lock
  sections and cause a NullPointerException. A concurrent actual-class
  regression reproduces that exact failure against 6293a20; the repaired
  class passes 1,000 contended cancel/flush selections, ordered frame numbers,
  queued-capture priority and disconnected stop on the JDK. Its additive
  Windows check makes the media3 count 36. Actual ART regression execution
  passes in 40402212195 and 40416959340 on both runners.
  Repair source f8f443f is pushed; integration cd0b849 (README only) is
  included via fa465c7; integration 117629e is included via c9b1412,
  preserving its complete Process regression and verified Unicode checks.
  Coordinator-approved ART patch 0591 adds a bounded
  camera-thread array-transition trace (SOA entry/decode/body/exit and wall/CPU,
  explicit incomplete/error labeling). It compiles in 40395297550 and
  produces runtime evidence in 40402212195; the extended flag/cause
  diagnostics execute in 40416959340.
- Earlier full CI **40386129131** at **6293a20ee08173d17bf3c643457d14b68ad74f9e**:
  terminal callback fix 6722364 plus native phase diagnostics 7c5024a.
  Integration 634a273 is included. All 28 job results are read: 20 success,
  six skipped and two failed runtime jobs (2022 **121797816741**, 2025
  **121797816842**). Each runner has 34 media3 PASS lines and exactly
  `1 test(s) failed`, the original device camera recording gate: **21/29
  encoded and independently decoded frames**, versus 61/60 in single process.
  Every accepted frame is encoded/muxed with zero queue drops or encode loss.
- Both new `Camera2 close delivers onClosed exactly once before its callback
  thread quits` checks pass on each runner. The terminal five-second lock
  cycle is removed: capture loops now end near collection completion, and
  started/result callback phase maxima are below 272 us in both modes.
  This terminal repair does not close the active throughput failure.
- Native phase evidence in that run locates the device slowdown in JNI array access,
  rather than MF: 2022 SetByteArrayRegion totals/maxes **1,594,570/153,561 us**
  across 22 reads, while MF capture totals 375,362 us (ReadSample 19,055 us).
  2025 has **958,136/104,695 us** across 30 reads, while MF totals 411,861 us
  (ReadSample 29,525 us). Single-process copies total only 480/357 us.
  Delivery also spends 157,450/436,574 us in ReleaseByteArrayElements
  (JNI_ABORT). Pinned ART source uses ScopedObjectAccess, array validation
  and memcpy/free here; that run does not separate entry, body and exit.
  Those totals alone do not identify a GC, JIT, scheduler or native crash
  cause; 40402212195 and 40416959340 provide the later entry/suspend proof.
- That run's package **121797816925** passes installed oatdump, app window/input
  and uninstall cleanup. E2e **121798915469** (2022) and **121798915169** (2025)
  each pass all four pinned transport fixtures, ten apps including Just Player,
  TIC-80 and Puzzles, association/shortcut launch and `0 unexpected failures`.
  Boot profile-vs-speed criteria pass (2022 JIT 421/436 ms, 2025 467/473 ms).
  This is a red full run, not a mergeable source or broader API claim.
- Previous full CI **40377453079**, attempt 1, exact source SHA
  **ad004619c279877dfbfa2927b0cc1114a9c8e7a0**, includes integration
  634a273 (README-only above verified oatdump integration f5ce6f64). All
  28 job conclusions and both runtime logs are read: 20 success, six skipped,
  two failed jobs. Windows-2022 **121769036527** and Windows-2025
  **121769038194** each end `1 test(s) failed`: only device camera throughput.
  Each passes **32 media3**, **12 part-1 device**, 32 surfaces, five native3,
  14 AOT2 and four AOT3 checks. There is no fully green claim.
- The real GESHER_CAMERA_TEST -> Camera2 -> recorder Surface -> H.264 MP4 ->
  independent decoded-picture pipeline records **61 frames in single process**
  on both runners, **20 device frames (2022)** and **27 (2025)**. Every accepted
  frame is encoded/muxed, with zero rejected frames, queue drops, encode
  failures or pending frames; drain succeeds. Picture/order remain correct.
  Original recording duration (2 seconds), 30+ frame requirement and all
  picture/tone/length thresholds remain unchanged.
- Opt-in phase evidence distinguishes active throughput from teardown. Device
  native-read phase totals/maxima are **1,720,977/182,060 us (2022)** and
  **1,329,584/131,342 us (2025)**. Delivery totals are 22,260/621,418 us;
  2022 also has one 158,542 us metadata operation. The 2022 result callback's
  5,039,719 us maximum is terminal work after collection, not five seconds of
  active production. Single-process traces also have terminal ~5 s started
  callbacks. Native/JNI sub-phase diagnostics were then prepared to distinguish
  MF pacing/ReadSample/conversion/copy from JNI and delivery waits;
  40386129131 above supplies those measurements.
- A separate terminal lock cycle is established by the pinned framework's
  bytecode: CameraDeviceImpl.close holds mInterfaceLock across disconnect;
  its local started/result callbacks acquire that lock; CameraDeviceUser
  joins the capture thread for 5 s inside disconnect. Fix 6722364 queues
  callbacks serially, as the interface's FLAG_ONEWAY proxy does, retaining
  arguments/order and logging target errors. It drains that queue without
  joining the callback executor; the capture thread alone closes its native
  handle after its last read. The fixture now waits for exactly one onClosed
  before quitting/joining its callback HandlerThread, with a separate PASS
  assertion in each mode. Those terminal checks pass in 40386129131; the
  separate active frame-throughput gate remains open.
- Own six Java service sources and RecordActivity compile with release 11;
  a focused real-dispatcher lock/order/error/lifetime check passes on the JDK,
  59-media3 parses, and the portable native trace header passes C++17
  -Wall/-Wextra/-Werror syntax checking. Native AOSP-facing builds remain CI-only.
- All four AudioRecord mode/runner cases report zero lost frames/overruns.
  NDK callback/read and cumulative input-xrun, Binder session, codec/mux,
  audio/Surface recorder, permission-denial and ImageReader checks pass.
  The complete Process regression passes on both runners; both modes finish
  without uncaught app/daemon exceptions. The earlier uninstrumented audio
  frequency failure remains unexplained; no signal/buffer threshold changed.
- Boot profile-vs-speed startup passes this run: 2022 JIT **419/429 ms**,
  interpreter 555/582; 2025 JIT **463/491 ms**, interpreter 646/689. The original
  10%/30 ms criterion is unchanged. Previous 40368511782 failed 2022 JIT
  **559/476 ms**, and the APK-vs-app-image artifact fix is not a demonstrated
  cause of the changed boot timing. The coordinator owns repeat boot timing
  diagnosis; retain the previous failure rather than claiming a known flake.
- Main build **121764302707** compiles Process/native_fonts and links both
  oatdump/dalvikvm. Media **121768388471** builds all three APKs/NDK libraries.
  Actual package **121769036621** passes installed oatdump inspection,
  window/input and device/data/association/toast/Start-menu uninstall cleanup.
  E2e2025 **121770110767** / e2e2022 **121770111046** each pass four pinned
  transport fixtures, all ten apps (Just Player 0.217 and required TIC-80
  1.01.00 included), association/shortcut launch and `0 unexpected failures`.
- Previous 40368511782 at 43cfe4e had 2025 zero failures/33 media3 PASS, 2022
  two failures (device camera 16 frames and boot JIT timing)/32 media3 PASS.
  40359757434 at 20b1d38 exposed four missing Process stub declarations plus
  device camera (19/22 frames); root's complete 644e7f8 follow-up is now
  independently verified. 40349479693 had videoapp fixture uninstall failures
  (fixed by its own uninstall) plus camera; 40330465222 had an uninstrumented
  AudioRecord failure and camera on 2022. Output prefill/separators preserve
  tone thresholds and pass repeatedly. 40329138943/40343220358 were superseded;
  the latter's quiet apt setup is now bounded. No generator assets changed.
- Keep the [source API inventory](media-api-inventory.md), preserved
  [313 missing NDK exports](handoff/native-api-coverage.json) and
  [media4](handoff/tracks/media4.md) (ADR 0064 reserved). Ordinary H.264 actually
  uses libavc after MF I420 rejection; successful MF/forced-soft coverage,
  physical audio routes, legacy Camera, recorder lifecycle/limits, output
  cumulative-xrun cycles, WebM video/audio interleaving, Java DRM/crypto,
  session/Windows controls and permission/user filtering remain explicit
  follow-ups. services3 owns advanced Camera2 contracts. No broad roadmap
  completion box is ticked; the coordinator transfers the 313 entry owners.
- Next: read both runtime logs, internal JNI entry/body/exit phases and
  e2e results in 40402212195, then select a source fix from that evidence.
  Preserve collection duration and every acceptance threshold.
  No integration/main merge or release action here.

### Done and verified
- **CI run 40129230078** (ci, windows-2022 and windows-2025, 0 failed each;
  package and e2e green; commit da91170): stage 1, part 1 (the engine,
  AudioTrack, AudioSystem, AudioManager and the system server's AudioService):
  - `PASS  media: the audio engine plays 8/16/24/32-bit and float PCM, mono and stereo, 8000..96000 Hz, streaming and static tracks, a loop, markers and periodic positions (media_probe tones)`
  - `PASS  media: the engine's capture has each tone at its frequency, duration and level (resampled to 48000 Hz; volume 0.5 at half the level)`
  - `PASS  media: WASAPI fails cleanly where there is no audio endpoint (WASAPI: no audio endpoint (0x80070490))`
    (locally, with an endpoint: `wasapi: WASAPI shared mode on Speakers (...), 48000 Hz, 2 channels, float, 40 ms buffered`)
  - `PASS  media: AudioTrack in mediaapp.apk: streaming (short, byte, direct ByteBuffer writes) and static tracks, 8-bit/16-bit/float, mono and stereo, a marker, periodic notifications, loop points, setPlaybackRate, getTimestamp`
  - `PASS  media: AudioManager in mediaapp.apk: stream volumes (aliases, set, adjust, mute), the ringer mode, getDevices, audio focus (a transient loss, the gain back, a loss), isMusicActive`
  - `PASS  media: mediaapp.apk's AudioTracks reach the output: each tone at its frequency, duration and level, at its stream's volume (none while the ringer is silent)`
  - `INFO  media: Media Foundation: ... AAC decoders: 1; MP3 decoders: 1; FLAC decoders: 1; Opus decoders: 1; H.264 decoders: 1; HEVC 0; VP9 0; AV1 0; MPEG-4 part 2 decoders: 1`
    (both runners: Media Foundation is there on the CI images).

### Stage 1 verified: ci run 40193603079 (commit 32cbb82)
Every job green, both test runners 0 failed, e2e 0 unexpected failures;
origin/phase4/integration 6111f0d merged. Both runners print:
- `PASS  media: AudioTrack in mediaapp.apk: streaming (short, byte, direct ByteBuffer writes) and static tracks, 8-bit/16-bit/float, mono and stereo, a marker, periodic notifications, loop points, setPlaybackRate, getTimestamp, AudioTrack.Builder's defaults`
- `PASS  media: AudioManager in mediaapp.apk: stream volumes (aliases, set, adjust, mute), the ringer mode, getDevices, audio focus (a transient loss, the gain back, a loss), isMusicActive`
- `PASS  media: MediaPlayer in mediaapp.apk: MP3, AAC (M4A and ADTS), Ogg Vorbis, Opus, FLAC, WAV (16 and 24-bit, mu-law) from raw resources, assets, a path and http; prepare and prepareAsync, completion, pause, seekTo, looping, errors`
- `PASS  media: MediaMetadataRetriever and SoundPool in mediaapp.apk: tags, MIME types and durations of an MP3, an M4A and a FLAC; two sounds loaded and played, one at twice its rate`
- `PASS  media: Ringtone and RingtoneManager in mediaapp.apk: the default ringtone, notification and alarm sounds are Gesher's; the default notification plays`
- `PASS  media: AAudio and OpenSL ES from an app's NDK library (mediaapp.apk's libmedia_ndk_test.so): a data callback stream, a blocking-write stream, a buffer queue player, a player of an asset by file descriptor; no input streams yet`
- `PASS  media: mediaapp.apk's sounds reach the output (AudioTrack, AudioManager volumes, MediaPlayer, SoundPool): each tone at its frequency, duration and level, at its stream's volume (none while the ringer is silent)`
- (and the engine lines of run 40129230078 again)
e2e: `PASS  e2e: org.billthefarmer.siggen 1.37 (Signal Generator) installs, draws its first frame (not blank), reacts to input, closes and its process ends`
(display 800x400; clicks on SQU and MUTE changed 1825 and 4458 pixels).

### How it got there (runs)
- 40138223997 (6a88e72): link error `fopen_utf8` (libFLAC's compat.h on
  _WIN32); generators not executable. Fixed: `compat/media/aosp/flac/
  fopen_utf8.c`, `git update-index --chmod=+x`.
- 40139309325: mediaapp stopped at its first MediaPlayer with the boot class
  loader's pre-allocated NoClassDefFoundError: `setDataSource(FileDescriptor,
  ...)` goes through `FileUtils.convertToModernFd` to MediaStore, the
  MediaProvider module's class. Fixed with the placeholder
  `app/java/android/provider/MediaStore.java`. Signal Generator: landscape-only
  views (0x0 on a portrait display) and a one-frame AudioTrack buffer
  (Builder without setBufferSizeInBytes); fixed with `"display": "800x400"`
  in apps.json and a minimum buffer for streaming tracks. media_probe analyze
  got hysteresis (codec noise at a tone's ends added zero crossings).
- 40143354361: mediaapp did not compile (a duplicate local). 40191461359:
  every AOSP fetch failed: aosp.lock had `system/media` twice after the
  devices track's merge (two fetches into one directory); now one line with
  both tracks' patterns.
- 40191708589: windows-2022 only: the OpenSL ES buffer-queue tone had a
  ~20 ms gap (1517.8 Hz measured for 1568: a normal-priority feeder under
  load); Signal Generator's first click missed (the installed layout is 52 px
  lower than a local run's). Fixed: the OpenSL feeder and the AAudio callback
  thread run at THREAD_PRIORITY_HIGHEST, the player's at ABOVE_NORMAL;
  clicks at 600,168 and 600,213.

### Remaining gaps (stage 1)
- No screen orientation: a landscape-only activity gets the device's display
  as it is (Signal Generator runs on an 800x400 display in e2e). Graphics/
  windows domain.
- MediaStore is a placeholder: no media provider (queries of its content
  URIs find no provider).
- Only PCM AudioTrack (no compressed/offload), no audio effects
  (`libaudioeffect_jni` stand-ins). CamcorderProfile reports the cameras' real
  sizes as MP4/H.264 profiles (docs/media-api-inventory.md).
- Audio input is stage 3.

### Exactly what is next
- Stage 2 is verified at 6aff13d (ci 40258833980, "Video" above); next: merge
  wip/media-soft (software decoders, WebM) once its run is green, then stage 3
  (capture). The older notes below are stage 1's.
Stage 2 (video), when the coordinator hands it over: MediaCodec and
MediaCodecList (audio decoding first: ExoPlayer apps use MediaCodec +
AudioTrack), MediaExtractor (written: `media_extractor_jni.cc`), MediaMuxer,
video to a Surface (SurfaceView/TextureView need the graphics track's
compositor), H.264 through Media Foundation (present on the CI images).
Stage 3: capture (AudioRecord's setup fails cleanly now; AAudio input answers
UNAVAILABLE; OpenSL recorder FEATURE_UNSUPPORTED).

### Debugging with a run's artifacts (no local build)
`gh run download <run> -n windows-x64 -n framework -n graphics -n angle -n
boot-image -n media -n native-libs` into one dist/, set ANDROID_ROOT etc. as
run-tests.ps1 does (framework-res.apk, build.prop, boot image, fonts), then
`dalvikvm -Xbootclasspath:... -Ximage:... com.gesher.app.Main <apk>
[--hidden-window]`, with GESHER_AUDIO_CAPTURE set (else it plays on the
speakers). A changed class on the boot class path can be tried by appending a
d8-dexed jar to -Xbootclasspath (the image still loads); a test Activity can
be swapped into mediaapp.apk's classes.dex (javac against small stubs, d8).

### Known pitfalls
- The Bash tool eats backslashes in inline scripts (`\\a` became a BEL in
  gesher.iss once; `\\n` became a newline): edit with the Edit tool or Python
  scripts written to files; check for control characters.
- Python on Windows writes CRLF unless `newline='\n'`.
- `workflow_dispatch` only works for workflows on the default branch: run
  media.yml through ci.
- GitHub API rate limit is shared by every agent: poll with
  `--interval 120`, fetch logs once.
- Static initializers (builtin libraries, bionic shim symbols) need OBJECT
  libraries, or the linker drops them.
- Natives are System V (`JNICALL`); the NDK callbacks the shim calls are
  System V function pointers, on threads that call `EnterLoadedCode()` first.
- CI runners have no audio endpoint (`0x80070490`); MF is present.
- Every Linux job that needs FFmpeg uses `.github/actions/install-ffmpeg`.
  Main keeps the downloaded .deb set in the Actions cache per runner image
  (exact key `ffmpeg-debs-v1-<ImageOS>-<ImageVersion>`, so a new image
  refreshes it), and branches restore it, so most runs never touch an apt
  mirror. Restored .deb files are trusted as main's cache entries; APT
  verifies only the downloads. On a miss only Ubuntu's own sources
  are updated, first through the runner's regional mirror and then through
  Canonical's archive, each attempt with its own bounds: forcing
  archive.ubuntu.com alone timed out `apt-get update` in about one media job
  in four (run 46420754203).

### Edits outside the media domain (all additive)
- `CMakeLists.txt`: `include(cmake/aosp/media.cmake)`.
- `compat/framework/android_runtime.cc`: one declaration and one table row
  (`gesher_media`, `android::register_gesher_media`).
- `.github/workflows/ci.yml`: the `media` job (`uses: media.yml`, needs
  framework); `test` needs `media` and downloads its artifact; `package`
  needs `media` and downloads it (the default sounds).
- `app/java/com/gesher/server/Services.java`: the `audio` registration now
  uses `AudioService.java` (the old inner silent `AudioService` class removed).
- `app/java/com/gesher/server/SettingsProvider.java`: one line,
  `AudioService.putDefaultSounds(system)`.
- `tools/package/gesher.iss` (media\audio\*) and `tools/package/gesher-app.ps1`
  (copies them to `$ANDROID_ROOT/media/audio`): the installer edit.
- `aosp.lock`: the new projects above (separate checkouts), and the audio
  patterns added to the devices track's `system/media` line.
- `docs/roadmap.md`: the Phase 8 checklist.
- `app/java/android/provider/MediaStore.java` (new): the MediaProvider
  module's MediaStore as a placeholder on the boot class path (no
  transcoding, no scanning, the content URIs), as ADR 0034's module
  placeholders.
- `tests/e2e/run-e2e.ps1`: an app's optional `"display": "WxH"` runs it on a
  device of its own with that display (GESHER_DISPLAY); `tests/e2e/apps.json`:
  Signal Generator and the `display` field in the comment.
- Stage 2: `patches/frameworks/base/0300-media-surfaceview-frames-without-compositor.patch`
  (SurfaceView draws its surface's frames); `aosp.lock`: SurfaceView.java in
  frameworks/base's sparse set; `compat/media/surface` compiled into hwui
  (`target_sources(hwui ...)` in media.cmake) and registering natives of
  SurfaceTexture, TextureView, TextureLayer, HardwareRenderer's texture layer,
  RecordingCanvas.nDrawTextureLayer, BLASTBufferQueue (update/getSurface/destroy)
  and Surface (createFromSurfaceTexture, getFromBlastBufferQueue) over the
  graphics stand-ins.
