// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
struct CrossSessionFileEvidence {
  DWORD broker_exit=ERROR_NOT_READY,client_exit=ERROR_NOT_READY;
  DWORD broker_receipt=0,client_receipt=0;
  char broker_stage[96]{},client_stage[96]{};
};
