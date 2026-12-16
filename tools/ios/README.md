# iPhone and iPad

Project Dodo's player on iOS: no Mac needed, a free Apple ID is enough. The app holds nothing of the game. It is
built here (the `iOS arm64` job of `.github/workflows/build.yml`: `ACNHRecomp-<version>-iOS.ipa`); the game's code
comes from your own copy, prepared on your computer like the desktop game folder.

**Status:** played on an iPhone (v0.13.0-ios1, 2026-12-16). On the default Vulkan path (MoltenVK) it slows down in
busy places; with the Metal backend (section 5) it stays smooth there. `nx.log` in the app's folder (Files app) says
what happened.

Needs: an iPhone or iPad with 8 GB of memory (iPhone 15 Pro or newer; A17 Pro / M1 or newer) on iOS 16+ and a
computer with the prepared game folder. The touch controls are drawn over the picture (`touch_layout.cpp`, as on
Android; `platform_ios_touch.cpp`) and hide while a paired controller is in use. Settings > Controls has their
options, among them "Run with the stick" (the stick pushed past its ring also holds B): off, B alone runs.

## 1. The game library (on the computer)

With the Windows package of the same version (the player and the library must come from the same build), prepare the
game folder for iPhone too. In the folder the launcher prepared (mods in it, e.g. `mods/gyroid`, are compiled in as
on the PC):

```
acnh_prepare.exe <game folder> --out <game folder> --platforms ios-arm64
```

or tick `ios-arm64` in the launcher's platforms. It makes `game/ios-arm64/libacnh_game.dylib` (built for macOS by
zig and marked iOS, `prepare/gamelib/gamelib.cpp` `mark_ios`).

## 2. Into the app

```
python tools\ios\add_game.py ACNHRecomp-<version>-iOS.ipa <game folder>
```

makes `ACNHRecomp-<version>-iOS-game.ipa`: the player with your library in its `Frameworks` (as `acnh_game.framework`, unsigned: the sideloading tool signs it with the app). It holds your recompiled
game: keep it to yourself.

## 3. Install

Sideload the `-game.ipa` with Sideloadly, AltStore or SideStore. The app asks for more memory than iOS gives by default
(`com.apple.developer.kernel.increased-memory-limit`, `acnh.entitlements`): AltStore, Sideloadly and Xcode keep it with
a free Apple ID; SideStore only after GetMoreRam's *Add Increased Memory Limit* for that App ID. Without it the game
stops for lack of memory.

## 4. The game folder (on the phone)

Copy into the app's folder (Files app > On My iPhone > Dodo, or the Apple Devices app on Windows: the device >
Files > Dodo) what the player reads from the game folder: `romfs` or `romfs.pak`, `spirv.pak`, `analysis`,
`config.ini`, `mods`, and `user` for your saves. Not `game/` (the library is in the app). Then open Dodo.

## 5. The Metal backend (faster)

The player draws through nxnative's NVN -> Metal layer (`third_party/nxnative`, `runtime/src/mtl/nxn_bridge.cpp`)
when the app's folder has a `metal` folder made for its nxnative commit. Without one it draws through Vulkan on
MoltenVK: that works, but in busy places (many objects on screen) the render thread cannot keep up with 60 FPS
(docs/NATIVE_METAL.md, iPhone), and Metal skips both translations. `nx.log` says which one it chose and why.
`[video] backend = vulkan` in `config.ini` keeps Vulkan; `backend = metal` forces Metal (the player then stops at start
without its folder: "cannot read the shader map" in `nx.log`).

The `metal` folder goes in the app's folder, beside `romfs`: the shader library of your game (`b-<chain>.img`) and its
tables (`dm/`: `shader_map.tsv`, `c1_full.tsv`, `cb_extent.tsv`, ...). It is made from your own copy of the game:
keep it to yourself. nxnative's own settings go in `metal/env.txt`, one `KEY=VALUE` a line.

A `metal` folder made for another player with the same nxnative commit works as it is (for example Project Horizons'
iOS player): the two must have the same `third_party/nxnative/UPSTREAM_COMMIT` and the same `DMSH_CHAIN`
(`third_party/nxnative/dm/gfx/nvn/dmsh_chain.h`). Copy it in the Files app from that app's folder to Dodo's.

### Making `metal` on a Mac

nxnative translates the shaders with Apple's Metal compiler, so this needs a Mac: not Windows or Linux. The folder is
what nxnative's own build of the game puts in its IPA for the graphics, taken out of it.

Needs: a Mac with Apple silicon, macOS 26.6 or newer, Xcode 27.2 with its iOS platform (Xcode > Settings >
Components), Homebrew and an arm64 Python 3.12 or newer; your game as `.nsp` or `.xci` files (the base game and the
3.0.3 update) and your `prod.keys`.

1. **nxnative at the player's commit** (the one in `third_party/nxnative/UPSTREAM_COMMIT`, not nxnative's newest: the
   player loads only the shader library of its own translation chain):

   ```
   sudo xcode-select -s /Applications/Xcode.app
   xcodebuild -downloadComponent MetalToolchain
   git clone https://github.com/seedds/nxnative.git && cd nxnative
   git checkout <the commit in third_party/nxnative/UPSTREAM_COMMIT>
   brew install xcodegen zstd glslang
   python3 -m pip install lz4 "capstone>=5,<6" fonttools nsz zbic "backports.zstd; python_version < '3.14'"
   ```

   If a step fails, nxnative's `README.md` at that commit has its current setup.

2. **Its IPA of the game**, without the game files (`metal` does not need them):

   ```
   python3 scripts/build_ipa_from_nsp.py <folder with the game's .nsp files> -k <path of prod.keys> --romfs separate
   ```

   The first build takes 30 to 60 minutes (every shader is translated and compiled) and needs about twice the game's
   size plus 10 GB free. The IPA is written to the game's folder.

3. **`metal` out of that IPA**: in its app (`Payload/<name>.app`), `msl/b-<chain>.img` is the shader library and `dm/`
   holds the tables:

   ```
   mkdir ipa && cd ipa && unzip -q "<the IPA>"
   mkdir -p metal && cp Payload/*.app/msl/b-*.img metal/ && cp -R Payload/*.app/dm metal/
   ```

   The `.img` must be named `b-` and the `DMSH_CHAIN` of `dmsh_chain.h`; if not, step 1 used another nxnative commit.

4. **Onto the phone**: copy `metal` into Dodo's folder (Files app > On My iPhone > Dodo), beside `romfs`. From the next
   start `nx.log` says "metal: metal/ fits this player" and "metal: graphics through nxnative's NVN -> Metal layer".

Make it again when a new version of the player comes with another nxnative commit.

## How it differs from the desktop player

- Memory (`runtime/src/memory.cpp`, `nx/cpu.h`, `nx/runtime.h`): an app signed with a free Apple ID has only a
  few GB of address space, so the guest is one block the system places at startup (5.5 GB, else 5.0 or 4.6), instead
  of fixed ranges; the modules' address (`NX_BASE`) is read at run time by the game library. The recompiler switches
  on offsets from the module (`emit.cpp` `i_br`) so its jump tables stay constants.
- Platform (`runtime/src/platform_mac.cpp`, `NX_IOS`): SDL3 on UIKit, full screen in landscape, MoltenVK from the
  app's `Frameworks` (no Vulkan loader), the data folder is the app's `Documents`, the background counts as minimized.
- No movies' pictures yet (libvpx is not built for iOS): the movies play with black frames.

## Linking with LLVM's linker instead of zig's

If iOS refuses the game library ("code signature invalid" in `nx.log`) even after `add_game.py`, the library can be
linked by LLVM's Mach-O linker instead: get an `ld.lld.exe` (for example from llvm-mingw's `bin` folder, with the
DLLs beside it), copy it as `ld64.lld.exe`, and prepare with its path in `NX_IOS_LD64`:

    set NX_IOS_LD64=C:\tools\ld64\ld64.lld.exe
    acnh_prepare --exefs ... --romfs ... --out ... --platforms ios-arm64

The log then says "linking with ... (NX_IOS_LD64)". Everything else (add_game.py, sideloading) is the same.
