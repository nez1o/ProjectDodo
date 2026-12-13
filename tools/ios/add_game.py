#!/usr/bin/env python3
"""Puts the game library into the iOS player's IPA (tools/ios/README.md), on Windows, macOS or Linux.

    python tools/ios/add_game.py ACNHRecomp-<version>-iOS.ipa <game folder> [out.ipa]

<game folder> is the one acnh_prepare made with --platforms ios-arm64: its game/ios-arm64/libacnh_game.dylib goes in
the app's Frameworks as acnh_game.framework (iOS runs only code signed into the app; zig's signature is taken off,
the sideloading tool signs it with the app). Out: <ipa> with "-game" before .ipa, unless named.
Sideload that one (Sideloadly, AltStore, SideStore): it signs the app and the library with your Apple ID.

The result holds your recompiled game: keep it to yourself, like the game folder.
"""
import os
import struct
import sys
import zipfile

APP_DIR = "Payload/acnh.app/"
LIB = "libacnh_game.dylib"  # in the game folder (acnh_prepare)
FW = APP_DIR + "Frameworks/acnh_game.framework/"  # in the app (runtime/src/game_folder.cpp)
FW_PLIST = """<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key><string>en</string>
    <key>CFBundleExecutable</key><string>acnh_game</string>
    <key>CFBundleIdentifier</key><string>io.github.acnhrecomp.ios.game</string>
    <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
    <key>CFBundleName</key><string>acnh_game</string>
    <key>CFBundlePackageType</key><string>FMWK</string>
    <key>CFBundleShortVersionString</key><string>1.0</string>
    <key>CFBundleVersion</key><string>1</string>
    <key>CFBundleSupportedPlatforms</key><array><string>iPhoneOS</string></array>
    <key>MinimumOSVersion</key><string>16.0</string>
</dict>
</plist>
"""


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


def without_signature(data):
    """The library without zig's code signature, as `codesign --remove-signature` leaves it.

    zig signs what it links (ad hoc); acnh_prepare then marks the file iOS, which breaks that signature, and some
    sideloading tools keep a signature they find instead of making a new one: iOS then refused the library ("code
    signature invalid"). Unsigned, every tool signs it from scratch. Returns the bytes unchanged when unsigned."""
    ncmds, sizeofcmds = struct.unpack_from("<II", data, 16)
    off, sig, linkedit = 32, None, None
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, off)
        if size < 8:
            raise ValueError("bad load command")
        if cmd == 0x1D:  # LC_CODE_SIGNATURE: dataoff, datasize
            sig = (off, size) + struct.unpack_from("<II", data, off + 8)
        elif cmd == 0x19 and data[off + 8:off + 24].rstrip(b"\0") == b"__LINKEDIT":  # LC_SEGMENT_64
            linkedit = off
        off += size
    if sig is None:
        return data
    cmd_off, cmd_size, dataoff, datasize = sig
    if linkedit is None or dataoff + datasize != len(data):
        raise ValueError("the signature is not at the end of the file")
    out = bytearray(data[:dataoff])
    # __LINKEDIT ends where the signature started: filesize, vmsize (rounded to 16 KiB pages)
    fileoff, = struct.unpack_from("<Q", out, linkedit + 40)
    filesize = dataoff - fileoff
    struct.pack_into("<Q", out, linkedit + 32, (filesize + 0x3FFF) & ~0x3FFF)  # vmsize
    struct.pack_into("<Q", out, linkedit + 48, filesize)
    # the load command out, the ones after it moved up, zeros where the last one ended
    end = 32 + sizeofcmds
    out[cmd_off:end] = out[cmd_off + cmd_size:end] + bytes(cmd_size)
    struct.pack_into("<II", out, 16, ncmds - 1, sizeofcmds - cmd_size)
    return bytes(out)


def remove_command(out, cmd_off):
    """Takes the load command at cmd_off out of the header (bytearray), the ones after it moved up."""
    ncmds, sizeofcmds = struct.unpack_from("<II", out, 16)
    size = struct.unpack_from("<I", out, cmd_off + 4)[0]
    end = 32 + sizeofcmds
    out[cmd_off:end] = out[cmd_off + size:end] + bytes(size)
    struct.pack_into("<II", out, 16, ncmds - 1, sizeofcmds - size)


def as_apple_lays_out(data):
    """The library laid out as Apple's linker does (unsigned input: without_signature first).

    zig's linker leaves each segment's sizes at its contents' end and puts an LC_LOAD_DYLINKER in a dylib; Apple's
    ld pads every segment but __LINKEDIT to the next one (whole 16 KiB pages) and gives a dylib no LC_LOAD_DYLINKER.
    iOS refused zig's library after signing ("code signature invalid") where the app's own Apple-linked code loads,
    so the file is made to look like the latter. The bytes added to a segment are the zeros already between them."""
    out = bytearray(data)
    ncmds = struct.unpack_from("<I", out, 16)[0]
    off, segs, dylinker = 32, [], None
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", out, off)
        if cmd == 0x19:  # LC_SEGMENT_64: vmaddr, vmsize, fileoff, filesize at +24
            segs.append((off, bytes(out[off + 8:off + 24]).rstrip(b"\0")) + struct.unpack_from("<QQQQ", out, off + 24))
        elif cmd == 0xE:  # LC_LOAD_DYLINKER
            dylinker = off
        off += size
    segs.sort(key=lambda s: s[2])  # by vmaddr
    for k, (soff, name, va, vs, fo, fs) in enumerate(segs[:-1]):
        if name == b"__LINKEDIT":
            continue
        nva, nfo = segs[k + 1][2], segs[k + 1][4]
        new_fs = fs
        if fs and nfo > fo + fs and not any(out[fo + fs:nfo]):
            new_fs = nfo - fo
        new_vs = min(max(vs, new_fs) + 0x3FFF & ~0x3FFF, nva - va)
        if new_vs < max(vs, new_fs):
            raise ValueError(f"segment {name!r} would overlap the next one")
        struct.pack_into("<Q", out, soff + 32, new_vs)
        struct.pack_into("<Q", out, soff + 48, new_fs)
    if dylinker is not None:
        remove_command(out, dylinker)
    return bytes(out)


def with_icon_and_name(data, icons, name):
    """The app's Info.plist with the home screen icon files and display name."""
    import plistlib
    pl = plistlib.loads(data)
    if name:
        pl["CFBundleDisplayName"] = name
    phone = sorted({i.split("@")[0] for i in icons if "~ipad" not in i})
    pad = sorted({i.split("@")[0] for i in icons if "~ipad" in i} | set(phone))
    if phone:
        pl["CFBundleIcons"] = {"CFBundlePrimaryIcon": {"CFBundleIconFiles": phone}}
        pl["CFBundleIcons~ipad"] = {"CFBundlePrimaryIcon": {"CFBundleIconFiles": pad}}
    fmt = plistlib.FMT_BINARY if data.startswith(b"bplist") else plistlib.FMT_XML
    return plistlib.dumps(pl, fmt=fmt)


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
    # Optional: <folder>/ios_icon/AppIcon60x60@2x.png, @3x (and AppIcon76x76@2x~ipad.png) for the home screen, and
    # name.txt for the name under it. They come from the player's own game, so they go in here, never in the public build.
    icon_dir = os.path.join(folder, "ios_icon")
    icons = sorted(f for f in os.listdir(icon_dir) if f.startswith("AppIcon") and f.endswith(".png")
                   and "-1024" not in f) if os.path.isdir(icon_dir) else []
    name = ""
    if os.path.isfile(os.path.join(icon_dir, "name.txt")):
        with open(os.path.join(icon_dir, "name.txt"), encoding="utf-8") as f:
            name = f.read().strip()
    with zipfile.ZipFile(ipa) as src:
        names = src.namelist()
        if APP_DIR + "Info.plist" not in names:
            print(f"{ipa}: not the player's IPA (no {APP_DIR}Info.plist)")
            return 1
        tmp = out + ".part"
        with zipfile.ZipFile(tmp, "w", zipfile.ZIP_DEFLATED) as dst:
            for info in src.infolist():
                if info.filename == APP_DIR + "Frameworks/" + LIB or info.filename.startswith(FW):
                    continue  # an older library: replaced below
                if info.filename.startswith(APP_DIR + "AppIcon") and icons:
                    continue  # replaced below
                data = src.read(info.filename)
                if info.filename == APP_DIR + "Info.plist" and (icons or name):
                    data = with_icon_and_name(data, icons, name)
                dst.writestr(info, data, compress_type=info.compress_type)
            for icon in icons:  # the game's own icon (<folder>/ios_icon, private: from the player's game)
                zi = zipfile.ZipInfo(APP_DIR + icon)
                zi.external_attr = 0o100644 << 16
                zi.compress_type = zipfile.ZIP_DEFLATED
                with open(os.path.join(folder, "ios_icon", icon), "rb") as f:
                    dst.writestr(zi, f.read())
            # The library as a framework, as the app's signing expects code in Frameworks (game_folder.cpp)
            for name, data, mode in ((FW, b"", 0o40755), (FW + "Info.plist", FW_PLIST.encode(), 0o100644),
                                     (FW + "acnh_game", None, 0o100755)):
                zi = zipfile.ZipInfo(name)
                zi.external_attr = mode << 16
                zi.compress_type = zipfile.ZIP_STORED if name.endswith("/") else zipfile.ZIP_DEFLATED
                if data is None:
                    with open(lib, "rb") as f:
                        data = as_apple_lays_out(without_signature(f.read()))
                dst.writestr(zi, data)
    os.replace(tmp, out)
    print(f"{out}: the player with your game library ({os.path.getsize(lib) >> 20} MB). Sideload this one.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
