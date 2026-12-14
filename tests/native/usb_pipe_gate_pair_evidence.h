// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
// Fixed fixture-only receipts; this describes the exercised Win32 API path,
// not a production descriptor transfer or an application-visible workaround.
struct PipeGatePairEvidence {
  DWORD attempted=0,completed=0,same_object=0,relative_wait=MAXDWORD;
  DWORD control_held_wait=MAXDWORD,control_released_wait=MAXDWORD;
  DWORD source_pid=0,target_pid=0,session=0;
  wchar_t source_name[512]{},target_name[512]{};
};
