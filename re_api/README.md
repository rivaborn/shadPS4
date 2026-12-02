# The RE API (branch `re-api`)

A telemetry and inspection channel for reverse engineering, the same protocol as the user's Eden and Lichii forks
(`coding_workflow` `knowledge/switch-decompile-and-port/10-eden-automation.md`), adapted to the PS4. Its purpose is to
compare a game in the emulator with the same game recompiled by psrecomp (`<repos>\recompilers\ps4recomp`), whose
vendored shadPS4 is the same upstream commit, `8317cf44` (this branch's base).

Code: `src/core/re_api/re_api.{h,cpp}`, hooked in `Emulator::Run` (start), `Presenter::Present` (frames),
`Linker::Resolve` (HLE thunks); `DebugStateImpl::GuestThreadsCopy` lists the guest threads.

## Switches

| Variable                   | Effect                                                                                       |
| -------------------------- | -------------------------------------------------------------------------------------------- |
| `SHADPS4_RE_API_PORT=<n>`  | TCP server on 127.0.0.1:n; one command per line, one JSON object per reply                   |
| `SHADPS4_RE_HLE=1`         | every game import bound to a system-library function goes through a counting thunk           |
| `SHADPS4_RE_INPUT=<s>`     | scripted pad presses, psrecomp's `LARECOMP_INPUT` syntax: `<seconds>:<button>[:<ms>],...`     |
| `SHADPS4_RE_FPS_EVERY=<s>` | `[fps] <n> presents/s over <s> s, longest gap <ms> ms` on stderr (default 5, 0 off)           |
| `SHADPS4_RE_MEM_EVERY=<s>` | `[mem] commit <MB>, working set <MB> (peak commit <MB>)` on stderr (default 30, 0 off)        |

The `[fps]` and `[mem]` lines are psrecomp's, so the two logs compare line by line.

## Commands

| Command                                  | Reply                                                                          |
| ---------------------------------------- | ------------------------------------------------------------------------------ |
| `status`                                 | title, frames, fps, paused, HLE recording, uptime                              |
| `frames`                                 | presented frames; mean, p50, p95, p99, max of the last 600 frame times         |
| `modules`                                | index, name, base, end, entry of every loaded module                           |
| `threads`                                | guest threads: id, name, rip / rsp / rbp, rip as module+offset                 |
| `backtrace <tid>`                        | the thread's frame-pointer chain (32 frames), module+offset each               |
| `read <addr> <len>`                      | hex bytes (1 MB at most); refused unless every page is committed and readable  |
| `find <start> <end> <hex> [max]`         | addresses where the bytes occur (readable memory)                              |
| `pause`, `resume`                        | all guest threads                                                              |
| `hle count / top [n] / reset / dump <p>` | calls per system function, with the first and last caller as module+offset     |
| `screenshot <path.bmp>`                  | the window's client area                                                       |
| `pad <button> down/up/tap [ms]`          | the first controller                                                           |
| `mem`                                    | commit, working set, peak commit                                               |

Client: `python -I re_api/re_api.py [--port 7790] [--wait S] <command> ...`.

## Notes

- **The thunks:** `mov r11, slot; lock inc [r11]; push rax; ...; pop rax; jmp [r11+16]`. Only r11 is clobbered, which
  carries no argument in the SysV ABI; rax is saved because `al` holds the vector-register count of a variadic call.
  Imports are bound once at load, so recording is chosen at start (`SHADPS4_RE_HLE`), and `hle reset` zeroes the
  counts.
- **Addresses differ from psrecomp:** the emulator puts the eboot at `0x7630000` and system libraries near
  `0x7000_0000_0000`; psrecomp uses fixed bases (eboot at `0x8_0000_0000`). Compare as module+offset.
- **Backtraces** follow rbp, so they work in the game's code and stop in host code (system libraries, the driver),
  which is built without frame pointers.

## Building on Windows

`powershell -File re_api\build.ps1` (output `build-re\shadPS4.exe`). It uses Visual Studio's MSVC environment and its
CMake + Ninja, with MSYS2 UCRT64's `clang-cl` instead of Visual Studio's LLVM component. Two fixes for that compiler:

- `-DHAVE_ENDIAN_H=0`: MSYS2's clang has an `endian.h` in its resource folder, so libressl found it and skipped its
  Windows byte-order macros (`be32toh` undeclared).
- `-DRE_API_RT_SHIM=ON` (`src/core/re_api/rt_shim.c`): `__udivti3` for `NativeClock`'s 128-bit division. Upstream's
  LLVM provides it in compiler-rt; MSYS2's compiler-rt archive is MinGW's and pulls in MinGW's stack-protector symbols.

Run it with a `user` folder beside the exe (portable mode), so `%APPDATA%\shadPS4` is never touched:

```
cd build-re; mkdir user
SHADPS4_RE_API_PORT=7790 SHADPS4_RE_HLE=1 ./shadPS4.exe -g <game>/eboot.bin
```

First run (2026-12-02, Bloodborne CUSA03173 1.09): the title screen at about 70 s, 30 fps; 485 system functions bound
and 157 called in 73 s. `gettimeofday` was called 1.59 billion times (about 21 million a second, from eboot +0x20e2708
and +0x2034b08).
