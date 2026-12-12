// Gesher: OP_RECORD_AUDIO while an app records (docs/appops.md "Microphone").
//
// In place of audioserver's AudioPolicyService::startInput/stopInput (ServiceUtilities
// startRecording/finishRecording) and its OpRecordAudioMonitor. Once the app process's
// Java host is installed, StartRecordingOp is the capture engine's access gate
// (capture.h), so every start of a recorder (AudioRecord, AAudio and OpenSL ES input,
// MediaRecorder's audio) starts the op for this process's app, and its stop, failure or
// release finishes it. A revoked RECORD_AUDIO or MODE_ERRORED denies the start
// (PermissionChecker's hard denial); MODE_IGNORED, or MODE_FOREGROUND while the UID is
// in the background, starts the stream muted (a soft denial: the client is silenced).
// Later mode changes mute or unmute the started stream.
//
// Nothing here knows Java: the host (audio_record_jni.cc) supplies the policy.
#pragma once

#include <cstdint>
#include <memory>

#include "capture.h"

namespace gesher::media {

struct RecordingOpHost {
  // Starts the op for session `cookie` and reports its muted state through
  // SetRecordingOpMuted; returns a nonzero host handle, or 0 when denied.
  int64_t (*start)(int64_t cookie) = nullptr;
  // Finishes the op of a started session.
  void (*finish)(int64_t handle) = nullptr;
};
// Installs the host and makes StartRecordingOp the capture access gate.
void SetRecordingOpHost(RecordingOpHost host);

// The host's report of a session's state: muted while the op is not allowed. A session
// is muted until its first report; reports for finished sessions are ignored.
void SetRecordingOpMuted(int64_t cookie, bool muted);

// The capture access gate: a started op session, or null when the start is denied.
std::shared_ptr<CaptureAccess> StartRecordingOp();

}  // namespace gesher::media
