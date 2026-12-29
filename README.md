# Mac Roblox and Roblox Studio on Windows, without a VM

Runs the Mac versions of Roblox Player and Studio as normal Windows programs. This project takes the
place of the macOS kernel below them, and passes graphics, sound, input and web pages on to Windows.

It is a compatibility layer, like Wine. The Roblox applications are not modified.

## Download

Needs Windows 10 version 1803 or newer.

[Releases](../../releases) are made automatically for every new Mac version of Roblox:

| Release | What it is |
| --- | --- |
| `live` | the version Roblox ships right now |
| `beta` | the next version, as soon as it can be downloaded and before it goes live |

Each release holds `RobloxMac-<channel>-<version>.exe`. Double-click it to start Player.

## Start Studio

On builds with Studio support, add `--studio` to the program's Windows shortcut target, **after** the closing quote.
For example, if you renamed the download to `Roblox Mac.exe`, run this in PowerShell:

```powershell
& ".\Roblox Mac.exe" --studio
& ".\Roblox Mac.exe" --studio "C:\Projects\My Place.rbxlx"
```

The first start installs the full Mac editor from Roblox, not the Mac installer. Allow at least 2 GB free **after**
the Mac runtime is unpacked. Studio follows the live `MacStudio` feed even when Player is on beta. Sign in normally
in Studio. Some sign-in screens need the Microsoft Edge WebView2 Runtime.

Player uses `%LOCALAPPDATA%\MacRoblox`; Studio uses `%LOCALAPPDATA%\MacRobloxStudio`. The apps have separate
settings, updates, browser data and logs. Studio uses Ctrl for Mac Command shortcuts. To open a local `.rbxl` or
`.rbxlx`, pass its path as above or drop it on either launcher. **External places are copied** into
`%LOCALAPPDATA%\MacRobloxStudio\files\root\Users\player\Documents`, with a number added if the name is taken.
Edit that copy; opening a place already in this folder uses it directly. Repair preserves this folder.

Older releases don't recognize `--studio`. After building the code below, use `--replace` with `build\Roblox.exe`
to update an existing Player package, or make a new package from your Mac files.

## Build

You need MinGW-w64 GCC and a Unix shell such as Git Bash or MSYS2. No Python and no Mac files.

```sh
sh build.sh
```

That makes `build/RobloxTest.exe` (the console tools), `build/Roblox.exe` (Player by default) and
`build/RobloxStudio.exe` (Studio by default). The launchers do not include the Mac files yet.

## Make a packed launcher

First get the Mac files, on a Mac with the command line tools (the workflow below does this on a GitHub runner):

```sh
clang -arch x86_64 -O2 src/mac/collect.c -o collect
./collect macfiles
```

Then on Windows, with the `macfiles` folder copied over:

```sh
build/RobloxTest.exe --pack macfiles build/Roblox.exe "dist/Roblox Mac.exe"
build/RobloxTest.exe --pack macfiles build/RobloxStudio.exe "dist/Roblox Studio Mac.exe"
```

Run either command. The launcher resource selects the product, not the output filename. A standalone Studio pack
includes `RobloxStudio.app` and its Qt frameworks and opens Studio with no flag. A Player pack also supports
`--studio`: it unpacks just the Mac runtime into Studio's profile and fetches Studio separately on first use.

Packing scans the selected application's Intel Mach-O files, including universal libraries, then runs the app
with the full Mac cache available to find additional libraries it uses. Supply a version upload id from the
**matching product** to pin a build, and `beta` after it to keep a preview from being replaced by an older live build.

| Command | What it does |
| --- | --- |
| `--pack <mac files> <program.exe> <out.exe> [version] [live\|beta]` | makes a complete program |
| `--replace <packed.exe> <program.exe> <out.exe>` | puts a new build of the code into a complete program, in seconds |
| `--test <program.exe> [screenshot.png]` | starts it in a background window with an empty profile and checks it |
| `--studio --test <player-pack.exe> [screenshot.png]` | installs Studio into an empty test profile and checks the editor window, mouse input and redraw after resize |

`--replace` is enough when only the code changed. Match the original launcher type: Player to Player or Studio to
Studio. Use `--pack` again when the Mac files changed. For unpacked development, put `root` and `dyld` under
`macdata` for Player or `studio-macdata` for Studio beside the launcher, along with the collector's other files.

## Automatic releases

| Workflow | What it does |
| --- | --- |
| `check` | builds with two compilers on two Windows versions, and the collector on macOS |
| `watch` | looks every 5 minutes (GitHub may run it late) for a new Mac version of Roblox and releases it; a beta that passed its test is published as live without rebuilding |
| `release` | collects the Mac files, packs Player and checks both Player and `--studio` before publishing |

The release checks run on Windows Server 2022 and 2025. Studio must paint a nonblank client and respond to input,
not just show its splash screen. These are signed-out startup checks; they don't exercise editing or publishing
with a Roblox account. A failed release opens an issue and is tried again once that issue is closed.

`release` keeps what rarely changes in the GitHub cache. The Mac files are collected again only when the macOS build of
the runner, `src/mac/collect.c` or `src/include/usedlibs.inc` changes. `--pack` keeps compressed pieces in the folder named by `ROBLOX_PACK_CACHE`
and compresses again only the pieces that changed. On `main` the program is uploaded to a draft release while it is
tested, and the draft is published when the tests pass.

GitHub switches scheduled workflows off after 60 days without a commit; turn
`watch` on again in the Actions tab when that happens.

## Where things are

| Folder | What it does |
| --- | --- |
| `src/app` | `main.c` is the way in, `product.c` selects Player or Studio, `launcher.c` starts and watches the app, `packed_files.c` unpacks the .exe, `roblox_update.c` keeps it up to date, and `prepare.c`, `trim.c`, `pack.c` and `selftest.c` handle the build and test commands |
| `src/loader` | Brings the Mac code into memory: `shared_cache.c` (Apple's libraries), `macho_loader.c` (Roblox), `mac_hooks.c` (replaced Apple functions), `findcalls.c` (finds the kernel calls in Apple's libraries) |
| `src/kernel` | The macOS kernel's part: files, memory, threads, messages, network, window server |
| `src/graphics` | Windows input and OpenGL; `studio_surface.c` and `studio_window.c` display Qt's Mac drawing buffers and child viewports |
| `src/sound` | Mac sound on the Windows sound device |
| `src/web` | Web pages inside the app and question boxes |
| `src/mac` | The program that collects the Mac files on a Mac |
| `src/include` | Declarations shared by all folders |

Good places to start reading: `main()` in `src/app/main.c`, then `run_roblox()` in `src/app/launcher.c`.

## System calls and thread data

Mac code runs on the processor as it is. Where it would enter the macOS kernel, it jumps straight into this program:
`src/loader/thunks.c` replaces each `syscall` and the `mov` before it with a jump to a small thunk, and the thunk goes to
`syscallentry` in `src/kernel/trampolines.S`. No Windows exception is raised. In a test on a Zen 5 server a system call
took about 47 ns this way and about 1,950 ns as an exception.

Mac code finds per-thread data through `gs:`, which on Windows points at the thread's own block. The same file replaces
each such instruction with one that reads the Mac thread pointer from a Windows TLS slot. An instruction shorter than
five bytes, or one in an unusual form, is changed to `fs:` as before, and a system call that does not fit the pattern is
still caught as an exception. Windows clears a user-set FS base when a thread blocks in a Windows wait, so the FS base is
also put back after every system call.

How names work:

| Start of the name | Meaning |
| --- | --- |
| `g_` | a global variable |
| `hook_` | takes the place of an Apple function |
| `wrap_`, `real_` | our version of a Windows OpenGL function, and the original |
| `mac_` | a macOS system call or something on the Mac side |

## Graphics cards without OpenGL 4.1

At every start the launcher checks whether the graphics card offers what Roblox needs. When it does not, as in most
virtual machines, the program downloads [Mesa](https://www.mesa3d.org) once, checks that it is the expected file, and
the processor draws the picture instead. Menus work well that way, games are slow. The code is in
`src/graphics/software_graphics.c`.

## Roblox updates

At every start the launcher asks Roblox for the newest Mac version of the selected product. The old
version stays until the new one has opened its window. When that does not happen, the old one comes back and the new one
is skipped.

No address inside Roblox is used anywhere, so an update normally needs no change here. What can still break:

- Roblox starts to use a part of Apple's libraries that was trimmed away. The app says which one. Take the newest
  release, or run `--pack` again.
- Roblox starts to need a system call or an OpenGL function that is not there yet. The log shows it:
  `%LOCALAPPDATA%\MacRoblox\macload.log` or `%LOCALAPPDATA%\MacRobloxStudio\macload.log`. Logs can contain account
  details, so do not post them.

## PROOFS

![mac](macexample.png)

Switches for tests are environment variables:

| Switch | What it does |
| --- | --- |
| `ROBLOX_BACKGROUND_TEST=1` | the window ignores the real mouse and keyboard |
| `ROBLOX_NO_UPDATE=1` | never look for a new Roblox |
| `ROBLOX_VERBOSE=1` | log every file Roblox opens or misses |
| `ROBLOX_UPDATE_IN_TESTS=1` | also update during a background test |
| `ROBLOX_REPORT_STALLS=1` | log what every thread does when a frame is late |
| `ROBLOX_DUMP_THREADS_AFTER=<seconds>` | log what every thread does, once |
| `ROBLOX_TRACE_LIBRARIES=<names>` | log the first call of every function in these Apple libraries |
| `ROBLOX_GRAPHICS_CARD=<name>` | use another graphics card of this PC |
| `ROBLOX_SOFTWARE_GRAPHICS=1` | let the processor draw, whatever the graphics card is |
| `ROBLOX_TEST_NO_GRAPHICS=1` | act as if the graphics card cannot run Roblox |
| `ROBLOX_GL_DEBUG=1` | log complaints of the graphics driver |
| `ROBLOX_NO_SHARP_PICTURES=1` | show Roblox's pictures at the size it uploads them |
| `ROBLOX_NO_THUNKS=1` | catch system calls as exceptions and keep thread data on `fs:`, to compare or to find a bug |
| `ROBLOX_TEST_PAGE=<address>` | open a page in the app's own web view |

# DISCLAIMER

> [!CAUTION]
> This is in *Beta* Bugs should be expected if you find something you want to add or remove please make a pull request!

> This was made for fun and shouldn't be used by Malicious Actors. Please refrain from slandering my name if you end up making a "Cheat" with this program as this was not designed for Malicious Practices.

> If you work at Roblox (justmagic ghosting king) feel free to contact me if you want this removed.

> [!IMPORTANT]
> For any issues or information you can directly contact me using information below:
>
>**DISCORD:** `credential_`
>
>**EMAIL:** [zzzzhubofficial@gmail.com](mailto:zzzzhubofficial@gmail.com)
>
> 
>**Do not be scared to contact me if you have questions or issues related to the GITHUB!**

If you appreciate my work a star would would be nice and also shows your support <3

_This repository is licensed under the terms of the **Diddy Protection Services**._

This means if you try to RESELL, or gain a profit from this without crediting me or diddy you will get oiled up and pibbly will be very angry at you dont get him mad.
