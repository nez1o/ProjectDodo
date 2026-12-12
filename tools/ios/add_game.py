#!/usr/bin/env python3
"""Puts the game library into the iOS player's IPA (tools/ios/README.md), on Windows, macOS or Linux.

    python tools/ios/add_game.py ACNHRecomp-<version>-iOS.ipa <game folder> [out.ipa]

<game folder> is the one acnh_prepare made with --platforms ios-arm64: its game/ios-arm64/libacnh_game.dylib goes in
the app's Frameworks (iOS runs only code signed into the app). Out: <ipa> with "-game" before .ipa, unless named.
Sideload that one (Sideloadly, AltStore, SideStore): it signs the app and the library with your Apple ID.

The result holds your recompiled game: keep it to yourself, like the game folder.
"""
import os
import struct
import sys
import zipfile

APP_DIR = "Payload/acnh.app/"
LIB = "libacnh_game.dylib"


def platform_of(lib):
    """LC_BUILD_VERSION's platform (2 = iOS), or None."""
    with open(lib, "rb") as f:
        head = f.read(32)
        if len(head) < 32 or struct.unpack_from("<II", head, 0) != (0xFEEDFACF, 0x0100000C):
            return None
        ncmds, sizeofcmds = struct.unpack_from("<II", head, 16)
        cmds = f.read(sizeofcmds)
    off = 0
    for _ in range(ncmds):
        if off + 8 > len(cmds):
            break
        cmd, size = struct.unpack_from("<II", cmds, off)
        if cmd == 0x32:
            return struct.unpack_from("<I", cmds, off + 8)[0]
        if cmd == 0x25:  # LC_VERSION_MIN_IPHONEOS
            return 2
        if size < 8:
            break
        off += size
    return None


def main():
    if len(sys.argv) not in (3, 4):
        print(__doc__.strip())
        return 2
    ipa, folder = sys.argv[1], sys.argv[2]
    out = sys.argv[3] if len(sys.argv) == 4 else os.path.splitext(ipa)[0] + "-game.ipa"
    lib = os.path.join(folder, "game", "ios-arm64", LIB)
    if not os.path.isfile(lib):
        print(f"not found: {lib}\nprepare the folder for iPhone first: acnh_prepare <game> --out \"{folder}\" "
              "--platforms ios-arm64")
        return 1
    if platform_of(lib) != 2:
        print(f"{lib} is not an iOS library (prepared with an acnh_prepare without ios-arm64?)")
        return 1
    if os.path.abspath(out) == os.path.abspath(ipa):
        print("the output must be another file than the IPA")
        return 1
    with zipfile.ZipFile(ipa) as src:
        names = src.namelist()
        if APP_DIR + "Info.plist" not in names:
            print(f"{ipa}: not the player's IPA (no {APP_DIR}Info.plist)")
            return 1
        tmp = out + ".part"
        with zipfile.ZipFile(tmp, "w", zipfile.ZIP_DEFLATED) as dst:
            for info in src.infolist():
                if info.filename == APP_DIR + "Frameworks/" + LIB:
                    continue  # an older library: replaced below
                dst.writestr(info, src.read(info.filename), compress_type=info.compress_type)
            zi = zipfile.ZipInfo(APP_DIR + "Frameworks/" + LIB)
            zi.external_attr = (0o100755 << 16)  # a regular file, rwxr-xr-x
            zi.compress_type = zipfile.ZIP_DEFLATED
            with open(lib, "rb") as f:
                dst.writestr(zi, f.read())
    os.replace(tmp, out)
    print(f"{out}: the player with your game library ({os.path.getsize(lib) >> 20} MB). Sideload this one.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
