// SPDX-FileCopyrightText: Copyright 2026 rivaborn (shadPS4 fork, branch re-api)
// SPDX-License-Identifier: GPL-2.0-or-later

// The RE API: a telemetry and inspection channel for reverse engineering, the same protocol as the Eden / Lichii
// forks' (coding_workflow knowledge/switch-decompile-and-port/10-eden-automation.md), adapted to the PS4, so a
// recompiled game (psrecomp) can be compared against the emulator. Everything is off unless its variable is set:
//   SHADPS4_RE_API_PORT=<port>   TCP server on 127.0.0.1; one command per line, one JSON object per reply ("help")
//   SHADPS4_RE_HLE=1             each game import bound to a system-library function goes through a counting thunk
//                                (count, first and last caller); "hle count|top|reset|dump"
//   SHADPS4_RE_INPUT=<script>    scripted pad presses, psrecomp's LARECOMP_INPUT syntax: "<s>:<button>[:<ms>],..."
// Always on (cheap): "[fps] ..." every 5 s and "[mem] ..." every 30 s on stderr, psrecomp's lines
// (SHADPS4_RE_FPS_EVERY / SHADPS4_RE_MEM_EVERY seconds, 0 off).
#pragma once

#include <string>
#include "common/types.h"

namespace Frontend {
class WindowSDL;
}

namespace Core::ReApi {

// Emulator::Run, once the window exists.
void Start(Frontend::WindowSDL* window, const std::string& title_id, const std::string& title);
// Presenter::Present, once per presented frame.
void OnPresent();
// scePadRead: the game's pad buffer (the first one), for SHADPS4_RE_WATCH_MEM's pad-relative addresses.
void NotePadBuffer(u64 addr);
// Linker::Resolve, for a game import bound to a system-library (HLE) function: returns the address to bind (a counting
// thunk with SHADPS4_RE_HLE=1, else `target`).
u64 WrapHle(u64 target, const std::string& library, const std::string& nid_name, const std::string& name);

} // namespace Core::ReApi
