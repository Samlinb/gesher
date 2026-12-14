# Recording (media3: docs/media.md "Recording", ADR 0059). Dot-sourced by run-tests.ps1,
# whose Check, NoDrive, $Dir, $root and $failed these use.
#
# CI runners have no microphone: the capture engine's source is a WAV file
# (GESHER_AUDIO_SOURCE), a second of 750 Hz for 0.4 s, silence, 1250 Hz for 0.4 s,
# silence, looped from its start each time recording starts; what is recorded is found
# and measured (media_probe analyze, or the test app's own zero crossings). The real
# WASAPI capture path must either open real hardware or report unavailable.
# Synthetic recordings below use separately named, default-OFF fixture builds.
. "$PSScriptRoot/../helpers/FixturePermissions.ps1"
. "$PSScriptRoot/../helpers/SharedLogBytes.ps1"

$m3Tmp = Join-Path $env:RUNNER_TEMP 'gesher-media3'
New-Item -ItemType Directory -Force $m3Tmp | Out-Null
$captureProbe = Join-Path $Dir 'media_probe-media-capture-test.exe'
$captureRuntime = Join-Path $Dir 'dalvikvm-media-capture-test.exe'
Remove-Item Env:GESHER_AUDIO_SOURCE -ErrorAction SilentlyContinue
CheckTimed 'media3: actual WASAPI packet and disconnect status contracts' "$Dir/capture_wasapi_contract_test.exe" @() @('WASAPI capture contracts:') 20
foreach ($case in @('missing', 'start-fails', 'disconnect', 'stop-race', 'release-race', 'reentrant', 'event-signal', 'event-command', 'event-wake', 'last-owner', 'stale-peer', 'fixture-env', 'record-op',
                    'opensl-missing', 'opensl-permission', 'opensl-descriptors', 'opensl-start', 'opensl-disconnect', 'recorder-start', 'recorder-disconnect', 'jni-read')) {
  CheckTimed "media3: unavailable/disconnected capture contract ($case)" "$Dir/capture_failure_contract_test.exe" @($case) @("capture failure ${case}:") 20
}
foreach ($case in @('fixture-env', 'fixture-bad-file')) {
  CheckTimed "media3: isolated capture fixture contract ($case)" "$Dir/capture_failure_fixture_test.exe" @($case) @("capture failure ${case}:") 20
}
if (-not (Test-Path -LiteralPath $captureProbe) -or -not (Test-Path -LiteralPath $captureRuntime)) {
  Write-Host 'FAIL  media3: isolated capture fixture binaries are missing'
  $failed++
  return
}

CheckTimed 'media3: actual ART GC CPU estimate preserves finite/unknown cases and guards zero CPU duration (pristine guard negative control)' `
  "$Dir/media_gc_estimate_test.exe" @() @(
    'MediaGcEstimateTest: 7 finite/zero/unknown production estimates passed',
    'MediaGcEstimateTest: pristine zero-CPU guard selects scaling; patched guard preserves estimate') 30

# The microphone's file: 48000 Hz mono 16-bit.
function WriteMicWav([string] $path) {
  $rate = 48000
  $samples = New-Object 'System.Int16[]' $rate
  for ($i = 0; $i -lt $rate; $i++) {
    $t = $i / $rate
    $v = 0.0
    if ($t -lt 0.4) { $v = 0.5 * [math]::Sin(2 * [math]::PI * 750 * $t) }
    elseif ($t -ge 0.5 -and $t -lt 0.9) { $v = 0.5 * [math]::Sin(2 * [math]::PI * 1250 * ($t - 0.5)) }
    $samples[$i] = [int16][math]::Round($v * 32767)
  }
  $ms = [IO.MemoryStream]::new()
  $w = [IO.BinaryWriter]::new($ms)
  $data = $rate * 2
  $w.Write([Text.Encoding]::ASCII.GetBytes('RIFF')); $w.Write([int](36 + $data))
  $w.Write([Text.Encoding]::ASCII.GetBytes('WAVEfmt ')); $w.Write([int]16); $w.Write([int16]1); $w.Write([int16]1)
  $w.Write([int]$rate); $w.Write([int]($rate * 2)); $w.Write([int16]2); $w.Write([int16]16)
  $w.Write([Text.Encoding]::ASCII.GetBytes('data')); $w.Write([int]$data)
  foreach ($s in $samples) { $w.Write($s) }
  $w.Flush()
  [IO.File]::WriteAllBytes($path, $ms.ToArray())
}
$micWav = Join-Path $m3Tmp 'mic.wav'
WriteMicWav $micWav

# Each regex must match a line of $Out (multi-line).
function LineCheck([string] $Name, [string] $Out, [string[]] $Patterns, [int] $Code = 0, [string] $Tag = '', [string[]] $Forbidden = @()) {
  $missing = @($Patterns | Where-Object { -not [regex]::IsMatch($Out, $_, 'Multiline') })
  $unexpected = @($Forbidden | Where-Object { [regex]::IsMatch($Out, $_, 'Multiline') })
  if ($Code -eq 0 -and $missing.Count -eq 0 -and $unexpected.Count -eq 0) {
    Write-Host "PASS  $Name"
    return
  }
  Write-Host "FAIL  $Name (exit $Code; missing: $($missing -join ' | '); unexpected: $($unexpected -join ' | '))"
  $script:failed++
  if ($Tag -and -not $script:m3Printed[$Tag]) {
    $script:m3Printed[$Tag] = $true
    ($Out -split "`n" | Where-Object { $_ -match 'RecordTest|persistent input:|GesherMedia|gesher-app|Exception|FATAL| F dalvikvm|JNI DETECTED|\s+at ' } |
      Select-Object -First 200) | Out-Host
  }
}
$script:m3Printed = @{}

# --- The capture engine (media_probe capture) --------------------------------------------
Remove-Item Env:GESHER_AUDIO_SOURCE -ErrorAction SilentlyContinue
$out = & "$Dir/media_probe.exe" capture 2>&1 | Out-String
$code = $LASTEXITCODE
if ($code -eq 0 -and $out -match 'capture: (WASAPI shared mode capture on [^\r\n]+)') {
  Write-Host "PASS  media3: the capture engine records from the default capture endpoint ($($Matches[1].Trim()))"
} elseif ($code -ne 0 -and $out -match 'capture unavailable:' -and $out -notmatch 'read 88200 frames') {
  Write-Host 'PASS  media3: the production capture engine reports unavailable instead of inventing silence'
} else {
  Write-Host "FAIL  media3: the capture engine without GESHER_AUDIO_SOURCE (exit $code)"
  Write-Host $out
  $failed++
}
$env:GESHER_AUDIO_SOURCE = $micWav
$rejectedSource = RunTimed "$Dir/media_probe.exe" @('capture') 15
if ($LASTEXITCODE -eq 0 -or $rejectedSource -notmatch 'isolated capture-test build') {
  Write-Host 'FAIL  media3: production capture accepted a synthetic microphone source'
  $failed++
} else { Write-Host 'PASS  media3: production capture rejects synthetic microphone configuration' }
$m3BufferOut = RunTimed $captureProbe @('capture-buffers') 15
$m3BufferCode = $LASTEXITCODE
foreach ($trace in @($m3BufferOut -split "`n" | Where-Object { $_ -match '^capture buffers' })) {
  Write-Host "INFO  media3: $($trace.Trim())"
}
LineCheck 'media3: a controlled unread capture stall loses frames in the 80ms ring while the configured one-second ring stays lossless' `
  $m3BufferOut @('capture buffers: bounded small-ring loss and configured-capacity zero loss passed') $m3BufferCode
$probeRec = Join-Path $m3Tmp 'probe-capture.wav'
$out = & $captureProbe capture $probeRec 2>&1 | Out-String
$code = $LASTEXITCODE
Check 'media3: the capture engine records GESHER_AUDIO_SOURCE''s file at 44100 Hz stereo (resampled from 48000 Hz mono), 2 s paced by the clock' {
  $global:LASTEXITCODE = $code
  $out
} @('capture: file ', '(48000 Hz, 1 channels, 1000 ms, looping)', 'capture: read 88200 frames')
$a = MediaSounds $probeRec
$want = @(@(750, 0.4), @(1250, 0.4), @(750, 0.4), @(1250, 0.4))
$problems = @()
if ($a.Sounds.Count -ne 4) { $problems += "$($a.Sounds.Count) sounds, not 4" }
for ($i = 0; $i -lt [math]::Min($a.Sounds.Count, 4); $i++) {
  $s = $a.Sounds[$i]
  if ([math]::Abs($s.Hz - $want[$i][0]) -gt $want[$i][0] * 0.02) { $problems += "sound $($i + 1): $($s.Hz) Hz" }
  if ([math]::Abs($s.Duration - $want[$i][1]) -gt 0.06) { $problems += "sound $($i + 1): $($s.Duration) s" }
  if ([math]::Abs($s.Rms - 0.354) -gt 0.354 * 0.15) { $problems += "sound $($i + 1): rms $($s.Rms)" }
}
if ($problems) {
  Write-Host "FAIL  media3: what the capture engine recorded is the source's tones ($($problems -join '; '))"
  Write-Host $a.Text
  $failed++
} else {
  Write-Host 'PASS  media3: what the capture engine recorded is the source''s tones: 750 Hz, 1250 Hz, 750 Hz, 1250 Hz, 0.4 s each, at their level'
}

# --- recordapp.apk (tests/apps/recordapp) ------------------------------------------------
# The expected lines, both modes. The microphone is GESHER_AUDIO_SOURCE's file; the camera
# GESHER_CAMERA_TEST's; the app's sounds (none) go to a capture file.
$t = 'RecordTest '
$recordChecks = @(
  @{ Name = 'MediaSession over the session service: info, metadata, playback state, queue, extras, controller transport and update callbacks, active sessions and release'
     P = @("${t}media session: info, metadata, state, queue, extras, play/pause/seek callbacks, active sessions and release") },
  @{ Name = 'AudioManager lists the input device (GESHER_AUDIO_SOURCE''s, as a built-in microphone)'
     P = @("${t}devices: 1 input\(s\) \[type 15, source true, name Gesher audio source\]") },
  @{ Name = 'AudioRecord: 16-bit mono 44100 Hz (getMinBufferSize, states, blocking reads, getTimestamp, a marker, periodic notifications, the routed device) and float stereo 48000 Hz through the Builder; what it read is the microphone''s tones at their level'
     P = @("${t}audiorecord 16-bit mono 44100: min buffer ok, state 1, recording 3, read 44100 frames, 750 Hz then 1250 Hz, level ok, timestamp true, marker true, periodic 8\+, routed to type 15",
           "${t}audiorecord float stereo 48000 \(builder\): channels 2, read 48000 frames, 750 Hz then 1250 Hz") },
  @{ Name = 'AAudio input (a data callback stream, a blocking read) and an OpenSL ES recorder (an Android simple buffer queue) from an app''s NDK library: the microphone''s tones'
     P = @("${t}ndk aaudio input callback: direction input, rate 48000, 48000 frames, callbacks 50\+, frames read all, xruns 0, 750 Hz then 1250 Hz",
           "${t}ndk aaudio input read: stereo 16-bit 44100, read 44100 frames, 750 Hz then 1250 Hz; requested capacity 44100, effective capacity 44100, captured \d+, frames read 44100, xruns 0, lossless true",
           'AAudio input open trace: 44100 Hz, requested capacity 44100, effective capacity 44100',
           'AAudio input stop trace: 44100 Hz, capacity 44100, requested 0 frames, returned 0 frames, captured \d+, read 44100, lost 0, xruns 0, timestamp \d+ ns',
           "${t}ndk opensl recorder: state recording, 16000 frames, 10 buffers, position 1 s, 750 Hz then 1250 Hz") },
  @{ Name = 'AAudio input overrun count is cumulative across three stop/start cycles with an unread capture ring'
     P = @("${t}ndk aaudio input overruns: 3 stop/start cycles, cumulative overruns 3\+") },
  @{ Name = 'MediaCodecList lists the encoders (H.264, AAC, Opus)'
     P = @("${t}codec list: avc encoder c2\.gesher\.avc\.encoder, aac encoder c2\.gesher\.aac\.encoder, opus encoder c2\.gesher\.opus\.encoder") },
  @{ Name = 'MediaCodec encoders and MediaMuxer: AAC into MPEG-4, Opus into WebM (the codec-config buffers, csd-0), read back by MediaExtractor and decoded to the tone'
     P = @("${t}encoder aac: c2\.gesher\.aac\.encoder, csd-0 2 bytes, config buffers 1, 40\+ packets; MPEG-4 by MediaMuxer: 1 track\(s\) \[audio/mp4a-latm 44100 Hz 2 ch\], 1\.\d s; decoded 1000 Hz",
           "${t}encoder opus: c2\.gesher\.opus\.encoder, OpusHead true, 40\+ packets; WebM by MediaMuxer: 1 track\(s\) \[audio/opus 48000 Hz 1 ch\], (0\.9|1\.\d) s; decoded 1000 Hz") },
  @{ Name = 'MediaCodec''s H.264 encoder from ByteBuffers and Images, and from an input Surface (Canvas): the parameter sets as csd-0/csd-1, key frames; MediaMuxer''s MPEG-4 decodes back to every color in order'
     P = @("${t}encoder h264 \(buffers and images\): c2\.gesher\.avc\.encoder, csd-0 SPS true, csd-1 PPS true, config buffers 1, 60 frames, key frames 2\+; MPEG-4 by MediaMuxer: 1 track\(s\) \[video/avc 320x240\], [12]\.\d s; decoded 60 frames, ordered true, colors \[red, lime, blue, white\]",
           "${t}encoder h264 \(input surface\): c2\.gesher\.avc\.encoder, 50\+ frames; MPEG-4 by MediaMuxer: 1 track\(s\) \[video/avc 320x240\], [12]\.\d s; decoded 50\+ frames, ordered true, colors \[red, lime, blue, white\]") },
  @{ Name = 'MediaMuxer: an MPEG-4 of H.264 and AAC, read by MediaExtractor and MediaMetadataRetriever (duration, the frame at 1.25 s)'
     P = @("${t}muxer mp4 \(video and audio\): 2 track\(s\) \[video/avc 320x240, audio/mp4a-latm 48000 Hz 1 ch\], 2\.\d s; retriever duration ok, frame at 1\.25 s 320x240 blue; audio 1000 Hz") },
  @{ Name = 'MediaRecorder, audio: AAC in MPEG-4 and ADTS, Opus in Ogg and WebM, getMaxAmplitude; each file read back has the microphone''s tones'
     P = @("${t}recorder aac mpeg4: max amplitude loud, 1 track\(s\) \[audio/mp4a-latm 44100 Hz 1 ch\], 1\.\d s, decoded 750 Hz then 1250 Hz",
           "${t}recorder opus ogg: max amplitude loud, 1 track\(s\) \[audio/opus 48000 Hz 1 ch\], [\d.]+ s, decoded 750 Hz then 1250 Hz",
           "${t}recorder opus webm: max amplitude loud, 1 track\(s\) \[audio/opus 48000 Hz 1 ch\], 1\.\d s, decoded 750 Hz then 1250 Hz",
           "${t}recorder aac adts: max amplitude loud, 1 track\(s\) \[audio/mp4a-latm 48000 Hz 1 ch\], [\d.]+ s, decoded 750 Hz then 1250 Hz") },
  @{ Name = 'MediaRecorder duration and size limits stop and finalize playable files without an application stop'
     P = @("${t}recorder duration limit: event 800 once, finalized within deadline before explicit stop",
           "${t}recorder file size limit: event 801 once, finalized within deadline before explicit stop") },
  @{ Name = 'MediaRecorder, video from its Surface (Canvas) with the microphone: H.264 and AAC in MPEG-4, every color in order, the frame at 1.25 s, the tones'
     P = @("${t}recorder surface: getSurface the same true, 2 track\(s\) \[video/avc 320x240, audio/mp4a-latm 44100 Hz 1 ch\], [12]\.\d s; video 45\+ frames, colors \[red, lime, blue, white\], frame at 1\.25 s 320x240 blue; audio 750 Hz then 1250 Hz") },
  @{ Name = 'MediaRecorder, video from the camera (Camera2: GESHER_CAMERA_TEST''s camera, a repeating request into getSurface()): H.264 in MPEG-4 with the test picture'
     P = @("${t}recorder camera \d+: 1 track\(s\) \[video/avc 320x240\], [12]\.\d s; video 30\+ frames, ordered true, the test picture true",
           "${t}recorder camera ready: completed recording sequence true") },
  @{ Name = 'Camera2 close delivers onClosed exactly once before its callback thread quits'
     P = @("${t}recorder camera close: onClosed exactly once before callback thread quit true, callback thread stopped true") },
  @{ Name = 'MediaCodec output into an ImageReader''s Surface: YUV pixels and default or explicit timestamps'
     P = @("${t}imagereader: decoder rendered 60 frames into the reader's surface; images 40\+ \(35 320x240 3 planes\), colors \[red, lime, blue, white\]",
           "${t}imagereader timestamps: pass",
           "${t}imagereader retained image: pass") },
  @{ Name = 'Gesher MediaCodec to ImageReader floor-resize path: exact decoded planes at four sizes, timestamps and owned teardown'
     P = @("${t}imagereader plane scaling: pass 4 sizes, exact decoded planes and timestamps, owned teardown") }
)
function RecordChecks([string] $Mode, [string] $Out, [int] $Code) {
  foreach ($trace in @($Out -split "`n" | Where-Object {
      $_ -match 'AudioRecord (read|stop) trace:|AAudio input (open|read|stop) trace:|RecordTest ndk aaudio input read:|MediaRecorder video trace:|RecordTest recorder camera trace:|camera: capture phase trace:|capturing at \d+x\d+ \(opened in|camera native trace:|camera JNI array trace:|camera suspend trace:|\bGC\b|Suspending all threads took|SuspendAll|ResumeAll|ThreadFlip|WaitForGcToComplete'
    } | Select-Object -Unique)) {
    Write-Host "INFO  media3 ($Mode): $($trace.Trim())"
  }
  # ART already supplies per-collection exclusive/total phase timings through
  # -verbose:heap. Keep timing groups, including unknown heavy phases,
  # instead of assuming KernelPreparation is the cause. Bound publication even
  # if a runtime produces an unexpectedly large number of collections/rows.
  $gcTimingGroups = 0
  $gcTimingRows = 0
  $gcTiming = $false
  # Device output includes both streamed stdout and the app log. Deduplicate
  # whole groups by the full native header (timestamp/pid/tid included), while
  # retaining repeated phase rows within a collection.
  $gcTimingHeaders = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
  foreach ($trace in @($Out -split "`n")) {
    if ($trace -match '\[Exclusive time\] \[Total time\]') {
      $gcTiming = $gcTimingHeaders.Add($trace.TrimEnd())
      if ($gcTiming) {
        ++$gcTimingGroups
        $gcTiming = $gcTimingGroups -le 64
      }
    }
    if ($gcTiming -and $gcTimingRows -lt 4096) {
      Write-Host "INFO  media3 GC phase ($Mode): $($trace.TrimEnd())"
      ++$gcTimingRows
    }
    if ($trace -match ': end, [0-9]') { $gcTiming = $false }
  }
  if ($gcTimingRows -eq 4096) {
    Write-Host "INFO  media3 GC phase ($Mode): publication reached 4096 rows; final group may be incomplete"
  }
  # A completed test must not hide a crashed daemon behind successful media
  # round trips (post-GC metrics previously killed ReferenceQueueDaemon).
  LineCheck "media3 ($Mode): recordapp completes without uncaught app or daemon thread exceptions" $Out @("^${t}done") $Code "record-$Mode" @(
    'Uncaught exception in system thread|Exception in thread "')
  foreach ($c in $recordChecks) {
    LineCheck "media3 ($Mode): $($c.Name)" $Out ($c.P + @("^${t}done")) $Code "record-$Mode"
  }
}

if (Test-Path "$Dir/recordapp.apk") {
  $bcpRec = (('core-oj', 'core-libart', 'core-icu4j', 'framework', 'gesher-app') | ForEach-Object { NoDrive "$Dir/$_.jar" }) -join ':'
  $dvmRec = @("-Xbootclasspath:$bcpRec", "-Ximage:$(NoDrive "$root/system")/framework/boot.art", '-Xint', '-Xusejit:false')
  # Grant the camera and microphone permissions used by this fixture only as
  # explicit isolated operator decisions. The APK retains its ordinary UID.
  $recordUid = Grant-FixturePermissions $captureRuntime $dvmRec (NoDrive "$Dir/services-tests.dex") `
    (NoDrive "$Dir/recordapp.apk") 'com.gesher.recordapp' @('android.permission.CAMERA', 'android.permission.RECORD_AUDIO')
  $recordIdentity = @{ GESHER_UID = [string]$recordUid; GESHER_BINDER_UID = [string]$recordUid }
  CheckTimed 'media3: Camera2 request selection is atomic against 1000 contended cancel/flush calls, with ordered frame numbers and queued-capture priority' "$Dir/dalvikvm.exe" `
    @($dvmRec + @('-cp', (NoDrive "$Dir/services-tests.dex"), 'gesher.services.CameraRequestRaceTest')) `
    @('CameraRequestRaceTest: 1000 contended cancel/flush selections, ordered frame numbers, queued priority and disconnected stop passed') 120
  CheckTimed 'media3: camera callback admission includes actual native metadata and blocked consumers' "$Dir/dalvikvm.exe" `
    @($dvmRec + @('-cp', (NoDrive "$Dir/services-tests.dex"), 'gesher.services.CameraCallbackAdmissionTest')) `
    @('CameraCallbackAdmissionTest: real native metadata, bounded requests/callbacks, ordered flush and nonjoining close passed') 120
  $env:GESHER_CAMERA_TEST = '1'
  $env:GESHER_MEDIA_TRACE_RECORD = '1'
  $env:GESHER_AUDIO_CAPTURE = Join-Path $m3Tmp 'out-single'
  New-Item -ItemType Directory -Force $env:GESHER_AUDIO_CAPTURE | Out-Null
  # Observe the existing collector's phase timings in record VMs only; the
  # standalone request-race regression above keeps its original VM options.
  $dvmRecTrace = $dvmRec + '-verbose:heap'
  # Single process.
  $recOut = Invoke-FixtureProcess $captureRuntime ($dvmRecTrace + @('com.gesher.app.Main', (NoDrive "$Dir/recordapp.apk"))) 600 $recordIdentity
  $recCode = $LASTEXITCODE
  [IO.File]::WriteAllText((Join-Path $m3Tmp 'record-single.txt'), $recOut)
  Write-Host "INFO  media3: $((($recOut -split "`n") | Where-Object { $_ -match 'GesherMedia.*(encoders:|capture:)|RecordTest codec list encoders' } | Select-Object -First 4 | ForEach-Object { $_.Trim() }) -join '; ')"
  RecordChecks 'single process' $recOut $recCode

  $savedVideoEncoders = [Environment]::GetEnvironmentVariable('GESHER_VIDEO_ENCODERS')
  try {
    $env:GESHER_VIDEO_ENCODERS = 'soft'
    $env:GESHER_TEST_CODEC_CONTROLS = '1'
    $codecOut = Invoke-FixtureProcess "$Dir/dalvikvm.exe" ($dvmRec + @('com.gesher.app.Main', (NoDrive "$Dir/recordapp.apk"))) 120 $recordIdentity
    $codecCode = $LASTEXITCODE
    Check 'media3: a live AVC encoder changes output rate and requests sync frames while preserving metrics and stream continuity' {
      $global:LASTEXITCODE = $codecCode
      $codecOut
    } @('RecordTest codec profiles: Baseline and Constrained Baseline selected and encoded, unsupported AVC profiles rejected',
        'RecordTest codec controls: live AVC rate and sync controls, ordered output, surface retirement, isolated metrics, and lifecycle passed')
  } finally {
    [Environment]::SetEnvironmentVariable('GESHER_VIDEO_ENCODERS', $savedVideoEncoders)
    Remove-Item Env:GESHER_TEST_CODEC_CONTROLS -ErrorAction SilentlyContinue
  }

  # The Gesher device: the app in a process of its own (logs/com.gesher.recordapp.log), its
  # environment the device's (GESHER_AUDIO_SOURCE, GESHER_CAMERA_TEST).
  $launcherRec = $dvmRecTrace + 'com.gesher.app.Launcher'
  $null = & $captureRuntime @($launcherRec + 'shutdown') 2>&1 | Out-String
  # Stage the same fixture PCM inside the read-only runtime tree. The child
  # can write captures only in its app data, not the runner's artifacts.
  $deviceMic = Join-Path $root 'system/etc/gesher-media3-mic.wav'
  New-Item -ItemType Directory -Force (Split-Path -Parent $deviceMic) | Out-Null
  Copy-Item -LiteralPath $micWav -Destination $deviceMic
  $env:GESHER_AUDIO_SOURCE = $deviceMic
  $env:GESHER_AUDIO_CAPTURE = Join-Path $root 'data/data/com.gesher.recordapp/fixture-capture'
  New-Item -ItemType Directory -Force $env:GESHER_AUDIO_CAPTURE | Out-Null
  try {
    $recordInstall = RunTimed $captureRuntime ($launcherRec + @('install', (NoDrive "$Dir/recordapp.apk"))) 180
    if ($LASTEXITCODE -ne 0) { throw "Record fixture installation prerequisite failed: $recordInstall" }
    $null = Grant-FixturePermissions $captureRuntime $dvmRec (NoDrive "$Dir/services-tests.dex") `
      (NoDrive "$Dir/recordapp.apk") 'com.gesher.recordapp' @('android.permission.CAMERA', 'android.permission.RECORD_AUDIO') `
      -Installed -ExpectedUid $recordUid
    $recordDeviceLog = Join-Path $root 'logs/com.gesher.recordapp.log'
    if (Test-Path -LiteralPath $recordDeviceLog) { Remove-Item -LiteralPath $recordDeviceLog -Force }
    $devOut = & $captureRuntime @($launcherRec + 'launch', (NoDrive "$Dir/recordapp.apk"), '--window', '--keep-task') 2>&1 | Out-String
    $devCode = $LASTEXITCODE
    $devOut += "`n" + (Get-Content -LiteralPath $recordDeviceLog -Raw -ErrorAction SilentlyContinue)
    [IO.File]::WriteAllText((Join-Path $m3Tmp 'record-device.txt'), $devOut)
    RecordChecks 'Gesher device' $devOut $devCode
  } finally {
    $null = & $captureRuntime @($launcherRec + 'shutdown') 2>&1 | Out-String
    $env:GESHER_AUDIO_SOURCE = $micWav
    Remove-Item -LiteralPath $deviceMic -ErrorAction SilentlyContinue
  }
  Remove-Item Env:GESHER_CAMERA_TEST, Env:GESHER_AUDIO_CAPTURE, Env:GESHER_MEDIA_TRACE_RECORD -ErrorAction SilentlyContinue

  # A real EGL producer keeps the same connection while two AVC codecs and a
  # recorder take successive exclusive leases. Decode all three actual files.
  # Use ordinary runtime/soft AVC; no synthetic camera or microphone is involved.
  $savedPersistentEncoder = [Environment]::GetEnvironmentVariable('GESHER_VIDEO_ENCODERS')
  $savedPersistentAudio = [Environment]::GetEnvironmentVariable('GESHER_AUDIO_SOURCE')
  $persistentPass = 'persistent input: PASS same EGL producer across codec-recorder-codec, exclusive owners, reset and release, 12 decoded frames'
  $persistentFiles = @(
    'persistent input: persistent-codec-first.mp4: decoded 3 real frames, colors and timestamps verified',
    'persistent input: persistent-recorder.mp4: decoded 6 real frames, colors and timestamps verified',
    'persistent input: persistent-codec-last.mp4: decoded 3 real frames, colors and timestamps verified')
  try {
    $env:GESHER_VIDEO_ENCODERS = 'soft'
    Remove-Item Env:GESHER_AUDIO_SOURCE -ErrorAction SilentlyContinue
    $persistentOut = RunTimed "$Dir/dalvikvm.exe" @($dvmRec + @('com.gesher.app.Main',
      '--activity', 'com.gesher.recordapp.PersistentInputActivity', (NoDrive "$Dir/recordapp.apk"))) 150
    $persistentCode = $LASTEXITCODE
    LineCheck 'media3: persistent input Surface reuses one actual EGL producer through codec/recorder/codec and decodes every expected pixel' `
      $persistentOut ($persistentFiles + @($persistentPass, 'persistent input: local EGL producer pid \d+ consumer pid \d+')) `
      $persistentCode 'persistent-local' @('persistent input: FAILED')

    $null = & "$Dir/dalvikvm.exe" @($launcherRec + 'shutdown') 2>&1 | Out-String
    $persistentLog = Join-Path $root 'logs/com.gesher.recordapp.log'
    $persistentOffset = if (Test-Path -LiteralPath $persistentLog) { (Get-Item -LiteralPath $persistentLog).Length } else { 0 }
    $persistentOut = RunTimed "$Dir/dalvikvm.exe" @($launcherRec + @('launch', (NoDrive "$Dir/recordapp.apk"),
      '--activity', 'com.gesher.recordapp.PersistentInputActivity', '--ez', 'persistent.remote', 'true', '--headless', '--keep-task')) 180
    $persistentCode = $LASTEXITCODE
    if (Test-Path -LiteralPath $persistentLog) {
      $persistentBytes = Read-SharedLogBytes $persistentLog
      if ($persistentBytes.Length -ge $persistentOffset) {
        $persistentOut += "`n" + [Text.Encoding]::UTF8.GetString($persistentBytes, [int]$persistentOffset,
          [int]($persistentBytes.Length - $persistentOffset))
      } else {
        $persistentOut += "`npersistent input: FAILED app log was truncated across launch"
      }
    }
    LineCheck 'media3: a separate EGL process keeps the parceled producer alive across all three native consumers' `
      $persistentOut ($persistentFiles + @($persistentPass, 'persistent input: separate EGL producer pid \d+ consumer pid \d+')) `
      $persistentCode 'persistent-device' @('persistent input: FAILED')
  } finally {
    $null = & "$Dir/dalvikvm.exe" @($launcherRec + 'shutdown') 2>&1 | Out-String
    [Environment]::SetEnvironmentVariable('GESHER_VIDEO_ENCODERS', $savedPersistentEncoder)
    [Environment]::SetEnvironmentVariable('GESHER_AUDIO_SOURCE', $savedPersistentAudio)
  }

  # Ordinary runtime, real EGL input and real software AVC. Verify every
  # decoded frame's submitted identifier across all three actual MP4 files.
  $savedRolloverEncoder = [Environment]::GetEnvironmentVariable('GESHER_VIDEO_ENCODERS')
  $savedRolloverAudio = [Environment]::GetEnvironmentVariable('GESHER_AUDIO_SOURCE')
  $rolloverPass = 'recorder rollover: PASS same EGL producer and recorder across 3 decoded MP4 files; ordered 802/803/801, caller fd closure and lifecycle verified'
  $rolloverFiles = @(0..2 | ForEach-Object {
    "recorder rollover: rollover-$_\.mp4: decoded \d+ actual EGL frame identifiers; key, CSD, orientation and timestamps verified"
  })
  try {
    $env:GESHER_VIDEO_ENCODERS = 'soft'
    Remove-Item Env:GESHER_AUDIO_SOURCE -ErrorAction SilentlyContinue
    $rolloverOut = RunTimed "$Dir/dalvikvm.exe" @($dvmRec + @('com.gesher.app.Main',
      '--activity', 'com.gesher.recordapp.RecorderRolloverActivity', (NoDrive "$Dir/recordapp.apk"))) 150
    $rolloverCode = $LASTEXITCODE
    LineCheck 'media3: recorder MP4 rollover preserves one live EGL producer and real decoded input identifiers' `
      $rolloverOut ($rolloverFiles + @($rolloverPass)) $rolloverCode 'rollover-local' @('recorder rollover: FAILED')

    $null = & "$Dir/dalvikvm.exe" @($launcherRec + 'shutdown') 2>&1 | Out-String
    $rolloverLog = Join-Path $root 'logs/com.gesher.recordapp.log'
    $rolloverOffset = if (Test-Path -LiteralPath $rolloverLog) { (Get-Item -LiteralPath $rolloverLog).Length } else { 0 }
    $rolloverOut = RunTimed "$Dir/dalvikvm.exe" @($launcherRec + @('launch', (NoDrive "$Dir/recordapp.apk"),
      '--activity', 'com.gesher.recordapp.RecorderRolloverActivity', '--headless', '--keep-task')) 180
    $rolloverCode = $LASTEXITCODE
    if (Test-Path -LiteralPath $rolloverLog) {
      $rolloverBytes = Read-SharedLogBytes $rolloverLog
      if ($rolloverBytes.Length -ge $rolloverOffset) {
        $rolloverOut += "`n" + [Text.Encoding]::UTF8.GetString($rolloverBytes, [int]$rolloverOffset,
          [int]($rolloverBytes.Length - $rolloverOffset))
      } else {
        $rolloverOut += "`nrecorder rollover: FAILED app log was truncated across launch"
      }
    }
    LineCheck 'media3: the device app independently decodes its three selected MP4 files after rollover' `
      $rolloverOut ($rolloverFiles + @($rolloverPass)) $rolloverCode 'rollover-device' @('recorder rollover: FAILED')
  } finally {
    $null = & "$Dir/dalvikvm.exe" @($launcherRec + 'shutdown') 2>&1 | Out-String
    [Environment]::SetEnvironmentVariable('GESHER_VIDEO_ENCODERS', $savedRolloverEncoder)
    [Environment]::SetEnvironmentVariable('GESHER_AUDIO_SOURCE', $savedRolloverAudio)
  }
} else {
  Write-Host 'FAIL  media3: recordapp.apk missing; persistent Surface and recorder rollover public API acceptance is required'
  $failed++
}
Remove-Item Env:GESHER_AUDIO_SOURCE -ErrorAction SilentlyContinue

# videoapp.apk asks for no RECORD_AUDIO (38-media.ps1 ran it): recording is refused.
if ($null -ne $videoOut) {
  Check 'media3: without RECORD_AUDIO recording is refused (videoapp.apk): the AudioRecord stays uninitialized, startRecording throws, MediaRecorder.setAudioSource throws' {
    $global:LASTEXITCODE = $videoExit
    $videoOut
  } @('VideoTest record without RECORD_AUDIO: AudioRecord state 0, startRecording IllegalStateException, MediaRecorder.setAudioSource RuntimeException')
}
if ($null -ne $videoDevice) {
  Check 'media3 (Gesher device): without RECORD_AUDIO recording is refused (videoapp.apk): the AudioRecord stays uninitialized, startRecording throws, MediaRecorder.setAudioSource throws' {
    $global:LASTEXITCODE = $videoDevice.Exit
    $videoDevice.Out
  } @('VideoTest record without RECORD_AUDIO: AudioRecord state 0, startRecording IllegalStateException, MediaRecorder.setAudioSource RuntimeException')
}
