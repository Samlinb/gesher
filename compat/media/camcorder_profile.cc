// Gesher media: CamcorderProfile / EncoderProfiles resolution from a camera's
// real supported sizes and Gesher's real MediaRecorder encoder capabilities.
#include "camcorder_profile.h"

#include <cstdint>

namespace gesher::media {
namespace {

// android.media.CamcorderProfile quality constants.
constexpr int kQualityLow = 0;
constexpr int kQualityHigh = 1;
constexpr int kQualityQcif = 2;
constexpr int kQualityCif = 3;
constexpr int kQuality480p = 4;
constexpr int kQuality720p = 5;
constexpr int kQuality1080p = 6;
constexpr int kQualityQvga = 7;
constexpr int kQuality2160p = 8;
constexpr int kQualityVga = 9;
constexpr int kQuality4kDci = 10;
constexpr int kQualityQhd = 11;
constexpr int kQuality2k = 12;
constexpr int kQuality8kUhd = 13;

// MediaRecorder / MediaCodecInfo constants matching compat/media/record/recorder.cc.
constexpr int kOutputFormatMpeg4 = 2;
constexpr int kVideoEncoderH264 = 2;
constexpr int kAudioEncoderAac = 3;
constexpr int kAvcProfileBaseline = 1;
constexpr int kAacObjectLc = 2;
constexpr int kDefaultDurationSecs = 30;
constexpr int kDefaultFrameRate = 30;
constexpr int kAudioBitrate = 128000;
constexpr int kAudioSampleRate = 48000;
constexpr int kAudioChannels = 1;

// QUALITY_480P is NTSC-width 720x480 or, as Android devices commonly report it,
// 704x480 or 640x480; the first of these the camera advertises is chosen.
constexpr CameraSize k480pSizes[] = {{720, 480}, {704, 480}, {640, 480}};

bool ExpectedSizeForQuality(int quality, int* width, int* height) {
  switch (quality) {
    case kQualityQcif: *width = 176; *height = 144; return true;
    case kQualityCif: *width = 352; *height = 288; return true;
    case kQuality480p: *width = 720; *height = 480; return true;
    case kQuality720p: *width = 1280; *height = 720; return true;
    case kQuality1080p: *width = 1920; *height = 1080; return true;
    case kQualityQvga: *width = 320; *height = 240; return true;
    case kQuality2160p: *width = 3840; *height = 2160; return true;
    case kQualityVga: *width = 640; *height = 480; return true;
    case kQuality4kDci: *width = 4096; *height = 2160; return true;
    case kQualityQhd: *width = 2560; *height = 1440; return true;
    case kQuality2k: *width = 2048; *height = 1080; return true;
    case kQuality8kUhd: *width = 7680; *height = 4320; return true;
    default: return false;
  }
}

int VideoBitrateForSize(int width, int height) {
  const int64_t pixels = static_cast<int64_t>(width) * static_cast<int64_t>(height);
  if (pixels <= 176LL * 144LL) return 256000;
  if (pixels <= 352LL * 288LL) return 768000;
  if (pixels <= 720LL * 480LL) return 2000000;
  if (pixels <= 1280LL * 720LL) return 5000000;
  if (pixels <= 1920LL * 1080LL) return 12000000;
  if (pixels <= 2560LL * 1440LL) return 20000000;
  return 40000000;
}

}  // namespace

bool ResolveCamcorderProfile(const std::vector<CameraSize>& sizes,
                             int quality,
                             bool has_aac_encoder,
                             CamcorderProfileSpec* out) {
  CameraSize chosen{};
  bool found = false;

  if (quality == kQualityLow || quality == kQualityHigh) {
    for (const CameraSize& s : sizes) {
      if (s.width <= 0 || s.height <= 0) continue;
      if (!found) {
        chosen = s;
        found = true;
        continue;
      }
      const int64_t area = static_cast<int64_t>(s.width) * static_cast<int64_t>(s.height);
      const int64_t best = static_cast<int64_t>(chosen.width) * static_cast<int64_t>(chosen.height);
      if (quality == kQualityLow) {
        if (area < best || (area == best && s.width < chosen.width)) chosen = s;
      } else {
        if (area > best || (area == best && s.width > chosen.width)) chosen = s;
      }
    }
  } else if (quality == kQuality480p) {
    for (const CameraSize& want : k480pSizes) {
      for (const CameraSize& s : sizes) {
        if (s.width == want.width && s.height == want.height) {
          chosen = s;
          found = true;
          break;
        }
      }
      if (found) break;
    }
  } else {
    int want_w = 0, want_h = 0;
    if (!ExpectedSizeForQuality(quality, &want_w, &want_h)) return false;
    for (const CameraSize& s : sizes) {
      if (s.width == want_w && s.height == want_h) {
        chosen = s;
        found = true;
        break;
      }
    }
  }

  if (!found) return false;
  if (out == nullptr) return true;

  CamcorderProfileSpec spec;
  spec.duration_secs = kDefaultDurationSecs;
  spec.quality = quality;
  spec.file_format = kOutputFormatMpeg4;
  spec.video_codec = kVideoEncoderH264;
  spec.video_bitrate = VideoBitrateForSize(chosen.width, chosen.height);
  // The camera's real rate at this size: a profile never asks for more than it delivers.
  spec.video_frame_rate = chosen.max_fps > 0 ? chosen.max_fps : kDefaultFrameRate;
  spec.video_width = chosen.width;
  spec.video_height = chosen.height;
  spec.video_profile = kAvcProfileBaseline;
  spec.chroma_subsampling = 0;
  spec.bit_depth = 8;
  spec.hdr_format = 0;
  if (has_aac_encoder) {
    spec.has_audio = true;
    spec.audio_codec = kAudioEncoderAac;
    spec.audio_bitrate = kAudioBitrate;
    spec.audio_sample_rate = kAudioSampleRate;
    spec.audio_channels = kAudioChannels;
    spec.audio_profile = kAacObjectLc;
  }
  *out = spec;
  return true;
}

}  // namespace gesher::media
