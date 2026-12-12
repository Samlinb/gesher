// Gesher media: CamcorderProfile / EncoderProfiles resolution from a camera's
// real supported sizes and Gesher's real MediaRecorder encoder capabilities
// (docs/media.md, docs/media-api-inventory.md).
#pragma once

#include <vector>

namespace gesher::media {

struct CameraSize {
  int width = 0;
  int height = 0;
  // The whole frame rate the camera really delivers at this size (CameraService's
  // camcorderProfileFrameRates); 0 when unknown (the recorder's 30 fps target then).
  int max_fps = 0;
};

struct CamcorderProfileSpec {
  int duration_secs = 30;
  int quality = 0;
  int file_format = 2;        // MediaRecorder.OutputFormat.MPEG_4
  int video_codec = 2;        // MediaRecorder.VideoEncoder.H264
  int video_bitrate = 0;
  int video_frame_rate = 30;
  int video_width = 0;
  int video_height = 0;
  int video_profile = 1;      // MediaCodecInfo.CodecProfileLevel.AVCProfileBaseline
  int chroma_subsampling = 0; // EncoderProfiles.VideoProfile.YUV_420
  int bit_depth = 8;
  int hdr_format = 0;         // EncoderProfiles.VideoProfile.HDR_NONE
  bool has_audio = false;
  int audio_codec = 0;        // MediaRecorder.AudioEncoder.AAC (3) when has_audio
  int audio_bitrate = 0;      // 128000 when has_audio
  int audio_sample_rate = 0;  // 48000 when has_audio
  int audio_channels = 0;     // 1 when has_audio
  int audio_profile = 0;      // MediaCodecInfo.CodecProfileLevel.AACObjectLC (2) when has_audio
};

// Resolves `quality` (android.media.CamcorderProfile.QUALITY_*) against a
// camera's real supported `sizes` and whether an AAC audio encoder is
// available. Returns false when `sizes` has no valid dimensions or `quality`
// is not supported by this camera. A named quality resolves only to a size the
// camera advertises (QUALITY_480P: 720x480, else 704x480, else 640x480). The
// frame rate is the camera's real rate at that size (Media Foundation's fastest
// type there, CameraSize::max_fps), else the recorder's 30 fps target.
bool ResolveCamcorderProfile(const std::vector<CameraSize>& sizes,
                             int quality,
                             bool has_aac_encoder,
                             CamcorderProfileSpec* out);

}  // namespace gesher::media
