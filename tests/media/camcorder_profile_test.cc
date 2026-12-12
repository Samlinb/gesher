// Unit tests for CamcorderProfile / EncoderProfiles resolution
// (compat/media/camcorder_profile.{h,cc}).
#include "compat/media/camcorder_profile.h"

#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

using gesher::media::CamcorderProfileSpec;
using gesher::media::CameraSize;
using gesher::media::ResolveCamcorderProfile;

int gFailures = 0;

void Check(bool cond, const char* msg, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL (line %d): %s\n", line, msg);
    ++gFailures;
  }
}

#define CHECK(c) Check((c), #c, __LINE__)

constexpr int kLow = 0;
constexpr int kHigh = 1;
constexpr int kQcif = 2;
constexpr int kCif = 3;
constexpr int k480p = 4;
constexpr int k720p = 5;
constexpr int k1080p = 6;
constexpr int kQvga = 7;
constexpr int k2160p = 8;
constexpr int kVga = 9;
constexpr int k4kDci = 10;
constexpr int kQhd = 11;
constexpr int k2k = 12;
constexpr int k8kUhd = 13;
constexpr int kTimeLapseLow = 1000;
constexpr int kTimeLapseHigh = 1001;
constexpr int kHighSpeedLow = 2000;
constexpr int kHighSpeedHigh = 2001;

void TestEmptyAndInvalidSizes() {
  CamcorderProfileSpec spec;
  CHECK(!ResolveCamcorderProfile({}, kLow, true, &spec));
  CHECK(!ResolveCamcorderProfile({}, kHigh, true, &spec));
  CHECK(!ResolveCamcorderProfile({}, k720p, true, &spec));
  CHECK(!ResolveCamcorderProfile({{0, 480}, {640, 0}, {-1, 480}}, kHigh, true, &spec));
}

void TestLowAndHighPickSmallestAndLargest() {
  const std::vector<CameraSize> sizes = {
      {1280, 720},
      {640, 480},
      {1920, 1080},
      {320, 240},
  };
  CamcorderProfileSpec low, high;
  CHECK(ResolveCamcorderProfile(sizes, kLow, true, &low));
  CHECK(low.quality == kLow);
  CHECK(low.video_width == 320 && low.video_height == 240);
  CHECK(low.file_format == 2 && low.video_codec == 2 && low.video_frame_rate == 30);
  CHECK(low.video_profile == 1 && low.bit_depth == 8 && low.hdr_format == 0);
  CHECK(low.has_audio && low.audio_codec == 3 && low.audio_sample_rate == 48000 &&
        low.audio_channels == 1 && low.audio_bitrate == 128000 && low.audio_profile == 2);

  CHECK(ResolveCamcorderProfile(sizes, kHigh, true, &high));
  CHECK(high.quality == kHigh);
  CHECK(high.video_width == 1920 && high.video_height == 1080);
  CHECK(high.video_bitrate > low.video_bitrate);
}

void TestExactStandardQualitiesOnly() {
  const std::vector<CameraSize> webcam = {{1280, 720}, {640, 480}, {320, 240}};
  CamcorderProfileSpec spec;

  CHECK(ResolveCamcorderProfile(webcam, k720p, true, &spec));
  CHECK(spec.video_width == 1280 && spec.video_height == 720);

  CHECK(ResolveCamcorderProfile(webcam, kVga, true, &spec));
  CHECK(spec.video_width == 640 && spec.video_height == 480);

  CHECK(ResolveCamcorderProfile(webcam, kQvga, true, &spec));
  CHECK(spec.video_width == 320 && spec.video_height == 240);

  // QUALITY_480P accepts the camera's 640x480.
  CHECK(ResolveCamcorderProfile(webcam, k480p, true, &spec));
  CHECK(spec.video_width == 640 && spec.video_height == 480 && spec.quality == k480p);

  // Resolutions not advertised by the camera must not be fabricated.
  CHECK(!ResolveCamcorderProfile(webcam, k1080p, true, &spec));
  CHECK(!ResolveCamcorderProfile(webcam, k2160p, true, &spec));
  CHECK(!ResolveCamcorderProfile(webcam, kQcif, true, &spec));
  CHECK(!ResolveCamcorderProfile(webcam, kCif, true, &spec));
  CHECK(!ResolveCamcorderProfile(webcam, k4kDci, true, &spec));
  CHECK(!ResolveCamcorderProfile(webcam, kQhd, true, &spec));
  CHECK(!ResolveCamcorderProfile(webcam, k2k, true, &spec));
  CHECK(!ResolveCamcorderProfile(webcam, k8kUhd, true, &spec));
}

void TestUnsupportedQualitiesRejected() {
  const std::vector<CameraSize> sizes = {{1920, 1080}, {640, 480}};
  CHECK(!ResolveCamcorderProfile(sizes, -1, true, nullptr));
  CHECK(!ResolveCamcorderProfile(sizes, 99, true, nullptr));
  CHECK(!ResolveCamcorderProfile(sizes, kTimeLapseLow, true, nullptr));
  CHECK(!ResolveCamcorderProfile(sizes, kTimeLapseHigh, true, nullptr));
  CHECK(!ResolveCamcorderProfile(sizes, kHighSpeedLow, true, nullptr));
  CHECK(!ResolveCamcorderProfile(sizes, kHighSpeedHigh, true, nullptr));
}

void Test480pPrefersNtscWidth() {
  CamcorderProfileSpec spec;
  CHECK(ResolveCamcorderProfile({{640, 480}, {704, 480}, {720, 480}}, k480p, true, &spec));
  CHECK(spec.video_width == 720 && spec.video_height == 480);
  CHECK(ResolveCamcorderProfile({{640, 480}, {704, 480}}, k480p, true, &spec));
  CHECK(spec.video_width == 704 && spec.video_height == 480);
  CHECK(!ResolveCamcorderProfile({{720, 576}, {800, 480}}, k480p, true, &spec));
}

void TestNoAacEncoderReportsNoAudio() {
  const std::vector<CameraSize> sizes = {{640, 480}};
  CamcorderProfileSpec spec;
  CHECK(ResolveCamcorderProfile(sizes, kHigh, false, &spec));
  CHECK(!spec.has_audio);
  CHECK(spec.audio_codec == 0 && spec.audio_bitrate == 0 && spec.audio_sample_rate == 0 &&
        spec.audio_channels == 0 && spec.audio_profile == 0);
}

void TestRealFrameRatePerSize() {
  // A webcam whose 1080p runs at 5 fps: its profiles report the rates it delivers.
  const std::vector<CameraSize> sizes = {{1920, 1080, 5}, {1280, 720, 30}, {640, 480, 60},
                                         {320, 240, 0}};
  CamcorderProfileSpec spec;
  CHECK(ResolveCamcorderProfile(sizes, kHigh, true, &spec));
  CHECK(spec.video_width == 1920 && spec.video_frame_rate == 5);
  CHECK(ResolveCamcorderProfile(sizes, k1080p, true, &spec));
  CHECK(spec.video_frame_rate == 5);
  CHECK(ResolveCamcorderProfile(sizes, k720p, true, &spec));
  CHECK(spec.video_frame_rate == 30);
  CHECK(ResolveCamcorderProfile(sizes, kVga, true, &spec));
  CHECK(spec.video_frame_rate == 60);
  // A size without a known rate keeps the recorder's 30 fps target.
  CHECK(ResolveCamcorderProfile(sizes, kLow, true, &spec));
  CHECK(spec.video_width == 320 && spec.video_frame_rate == 30);
}

void TestNullOutForHasProfile() {
  const std::vector<CameraSize> sizes = {{640, 480}, {320, 240}};
  CHECK(ResolveCamcorderProfile(sizes, kHigh, true, nullptr));
  CHECK(ResolveCamcorderProfile(sizes, kVga, true, nullptr));
  CHECK(!ResolveCamcorderProfile(sizes, k1080p, true, nullptr));
}

}  // namespace

int main() {
  TestEmptyAndInvalidSizes();
  TestLowAndHighPickSmallestAndLargest();
  TestExactStandardQualitiesOnly();
  TestUnsupportedQualitiesRejected();
  Test480pPrefersNtscWidth();
  TestNoAacEncoderReportsNoAudio();
  TestRealFrameRatePerSize();
  TestNullOutForHasProfile();
  if (gFailures != 0) {
    std::fprintf(stderr, "%d test failure(s)\n", gFailures);
    return EXIT_FAILURE;
  }
  std::printf("PASS media_camcorder_profile_test\n");
  return EXIT_SUCCESS;
}
