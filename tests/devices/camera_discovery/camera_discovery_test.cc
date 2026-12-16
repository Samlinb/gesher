// Copyright (C) 2026 The Gesher Authors. All Rights Reserved. See LICENSE.
// Compiles the unchanged production implementation with test-owned Windows
// boundary functions. No physical device is enumerated or opened.
#define GESHER_CAMERA_BROKER_HOST 1
#include "fakes.h"
// The MSVC rpcndr.h header, pulled in by the Windows/Media Foundation headers
// above, defines small as char; production camera_mf.cc names a local small.
// Drop that SDK macro so the unchanged production file compiles here.
#ifdef small
#undef small
#endif
#include "../../../compat/devices/camera_mf.cc"
#undef GetProcAddress
#undef GetTickCount64
#undef Sleep

using namespace gesher::devices::camera;
static int failures = 0, checks = 0;
#define EXPECT(c) do { ++checks; if (!(c)) { ++failures; std::printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

struct Run { std::vector<Device> devices; std::string status; int rounds; int activates; ULONGLONG ms; };
static Run Go(std::vector<DevSpec> specs) {
  g_specs = std::move(specs); g_clock = 0; g_sleeps = 0; g_round = -1; g_live_at_enum = -1; g_activate_calls = 0; g_shutdown_object_calls = 0; g_created_sources = g_shutdown_sources = 0;
  Run r; const auto t = g_clock;
  r.devices = EnumerateBrokerDevices(&r.status);
  r.ms = g_clock - t; r.rounds = g_round + 1; r.activates = g_activate_calls;
  std::printf("  rounds=%d activates=%d usable=%zu ms=%llu live_at_retry=%d leaks(act=%d src=%d rdr=%d) status=[%s]\n",
              r.rounds, r.activates, r.devices.size(), (unsigned long long)r.ms, g_live_at_enum,
              g_live_activates.load(), g_live_sources.load(), g_live_readers.load(), r.status.c_str());
  EXPECT(g_live_activates == 0); EXPECT(g_live_sources == 0); EXPECT(g_live_readers == 0);
  EXPECT(g_shutdown_object_calls == r.activates);
  EXPECT(g_shutdown_sources == g_created_sources);
  EXPECT(g_sleeps == (r.rounds == 2 ? 1 : 0));
  if (r.rounds == 2) EXPECT(g_live_at_enum == 0);
  return r;
}
static DevSpec Act(std::vector<HRESULT> a) { DevSpec s; s.activate = a; return s; }
static DevSpec Typ(std::vector<HRESULT> t) { DevSpec s; s.first_type = t; return s; }

int main() {
  SetEnvironmentVariableW(L"GESHER_CAMERA_TEST", nullptr);
  SetEnvironmentVariableW(L"GESHER_CAMERA_REAR_ID", nullptr);
  const HRESULT BUSY = HRESULT_FROM_WIN32(ERROR_BUSY);
  std::puts("A single device transiently busy, then ok -> one retry, device listed");
  { auto r = Go({Act({BUSY, S_OK})}); EXPECT(r.rounds == 2); EXPECT(r.devices.size() == 1);
    EXPECT(r.status.find("; retry: ") != std::string::npos); EXPECT(r.status.find("fake#") == std::string::npos);
    EXPECT(g_live_at_enum == 0); EXPECT(r.ms >= 140); }
  std::puts("B permission denial -> never retried");
  { auto r = Go({Act({E_ACCESSDENIED, S_OK})}); EXPECT(r.rounds == 1); EXPECT(r.devices.empty()); EXPECT(r.activates == 1); }
  std::puts("C mixed: dev0 ok, dev1 busy -> no retry, dev1 lost for process");
  { auto r = Go({Act({S_OK}), Act({BUSY, S_OK})}); EXPECT(r.rounds == 1); EXPECT(r.devices.size() == 1); }
  std::puts("D all busy then all ok -> retry, both listed");
  { auto r = Go({Act({BUSY, S_OK}), Act({HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION), S_OK})}); EXPECT(r.rounds == 2); EXPECT(r.devices.size() == 2); }
  std::puts("E busy + access denied -> no retry");
  { auto r = Go({Act({BUSY, S_OK}), Act({E_ACCESSDENIED, S_OK})}); EXPECT(r.rounds == 1); EXPECT(r.devices.empty()); }
  std::puts("F first native type preempted then ok -> retry");
  { auto r = Go({Typ({MF_E_VIDEO_RECORDING_DEVICE_PREEMPTED, S_OK})}); EXPECT(r.rounds == 2); EXPECT(r.devices.size() == 1);
    EXPECT(r.status.find("native type HRESULT 0xC00D3EA3") != std::string::npos); }
  std::puts("G first native type MF_E_NO_MORE_TYPES -> no retry");
  { auto r = Go({Typ({MF_E_NO_MORE_TYPES, S_OK})}); EXPECT(r.rounds == 1); EXPECT(r.devices.empty()); }
  std::puts("H slow (>=1.5s) transient first pass -> no retry");
  { DevSpec s = Act({BUSY, S_OK}); s.activate_sleep_ms = 1600; auto r = Go({s}); EXPECT(r.rounds == 1); EXPECT(r.devices.empty()); }
  std::puts("I always busy -> exactly two passes, empty");
  { auto r = Go({Act({BUSY})}); EXPECT(r.rounds == 2); EXPECT(r.devices.empty()); }
  std::puts("J missing id + busy -> no retry");
  { DevSpec s = Act({BUSY, S_OK}); s.has_id = false; auto r = Go({s}); EXPECT(r.rounds == 1); }
  std::puts("K no devices -> no retry");
  { auto r = Go({}); EXPECT(r.rounds == 1); }
  std::puts("L E_ACCESSDENIED in first native type -> no retry");
  { auto r = Go({Typ({E_ACCESSDENIED, S_OK})}); EXPECT(r.rounds == 1); }
  std::puts("M near-boundary: 1.4s transient first pass + slow retry -> total wall time");
  { DevSpec s = Act({BUSY, S_OK}); s.activate_sleep_ms = 1400; auto r = Go({s}); EXPECT(r.rounds == 2); EXPECT(r.devices.size() == 1); }
  std::puts("N source-reader creation transient, then success");
  { DevSpec s; s.create_reader = {BUSY, S_OK}; auto r = Go({s}); EXPECT(r.rounds == 2); EXPECT(r.devices.size() == 1); }
  std::puts("O native type transient + reader permission denial: no retry");
  { DevSpec s; s.create_reader = {E_ACCESSDENIED, S_OK}; auto r = Go({Typ({E_PENDING, S_OK}), s}); EXPECT(r.rounds == 1); EXPECT(r.devices.empty()); }
  std::puts("P reversed mixed permission denial + transient: no retry");
  { auto r = Go({Act({E_ACCESSDENIED, S_OK}), Typ({E_PENDING, S_OK})}); EXPECT(r.rounds == 1); EXPECT(r.devices.empty()); }
  std::puts("Q enumeration permission denial: no retry");
  { g_enum_status = E_ACCESSDENIED; auto r = Go({Act({BUSY, S_OK})}); EXPECT(r.rounds == 1); EXPECT(r.devices.empty()); EXPECT(r.activates == 0); g_enum_status = S_OK; }
  EXPECT(g_live_activates == 0); EXPECT(g_live_sources == 0); EXPECT(g_live_readers == 0);
  std::printf("RESULT checks=%d failures=%d\n", checks, failures);
  return failures ? 1 : 0;
}
