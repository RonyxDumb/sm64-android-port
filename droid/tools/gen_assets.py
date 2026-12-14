#!/usr/bin/env python3
"""
DroidNew asset generator.

Generates every build-time file the decomp normally derives from ROM-extracted
assets, WITHOUT needing the ROM.  Binary assets (textures, demo inputs, skybox
and cake tiles) are emitted as *placeholders*: correctly sized arrays whose
first 16 bytes carry a tag that the runtime asset installer (droid/src/core/
rom_assets.c) finds and overwrites with the real bytes taken from the user's
own ROM on first launch.  The resulting APK therefore ships no Nintendo data.

Placeholder tag layout (16 bytes):
    'D' 'R' 'D' 'A'   u32 asset_index (LE)   u32 sub_offset (LE)   u32 ~asset_index (LE)
"""
import argparse
import json
import os
import re
import subprocess
import sys

MAGIC = b"DRDA"


def write_if_changed(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    if os.path.exists(path):
        with open(path, "r") as f:
            if f.read() == text:
                return
    with open(path, "w") as f:
        f.write(text)


def tag_bytes(index, sub_offset, size):
    t = bytearray(MAGIC)
    t += index.to_bytes(4, "little")
    t += sub_offset.to_bytes(4, "little")
    t += ((~index) & 0xFFFFFFFF).to_bytes(4, "little")
    if size < 16:
        raise ValueError("asset too small for a tag")
    return bytes(t)


def placeholder_initializer(index, sub_offset, size):
    """Comma separated byte list: tag followed by zeroes (zeroes are compressed with a run)."""
    head = ",".join("0x%02X" % b for b in tag_bytes(index, sub_offset, size))
    rest = size - 16
    # Writing every zero keeps the array size exact and the file portable.
    lines = [head + ","]
    zeros = "0," * 64
    while rest >= 64:
        lines.append(zeros)
        rest -= 64
    if rest:
        lines.append("0," * rest)
    return "\n".join(lines) + "\n"


class Generator:
    def __init__(self, repo, out, version, cc, textconv):
        self.repo = repo
        self.out = out
        self.version = version
        self.cc = cc
        self.textconv = textconv
        self.assets = []  # (name, mio0_rom_offset or -1, rom_pos, size)
        with open(os.path.join(repo, "assets.json")) as f:
            self.asset_map = json.load(f)

    def add_asset(self, name, mio0, pos, size, chunk=0):
        self.assets.append((name, mio0, pos, size, chunk))
        return len(self.assets) - 1

    def asset_location(self, name):
        data = self.asset_map[name]
        size, positions = data[-2], data[-1]
        if self.version not in positions:
            return None
        pos = positions[self.version]
        mio0 = -1 if len(pos) == 1 else pos[0]
        return mio0, pos[-1], size

    # ------------------------------------------------------------------ textures
    def gen_textures(self):
        skyboxes = []
        for name in sorted(self.asset_map):
            if name.startswith("@") or not name.endswith(".png"):
                continue
            loc = self.asset_location(name)
            if loc is None:
                continue
            mio0, pos, size = loc
            if name.startswith("textures/skyboxes/"):
                skyboxes.append((name, mio0, pos, size))
                continue
            if name.startswith("levels/ending/cake"):
                self.gen_cake(name, mio0, pos, size)
                continue
            idx = self.add_asset(name, mio0, pos, size)
            out = os.path.join(self.out, name[: -len(".png")] + ".inc.c")
            write_if_changed(out, placeholder_initializer(idx, 0, size))
            # Some files include the raw (non .inc.c) converted texture name as well.
        for sb in skyboxes:
            self.gen_skybox(*sb)

    def gen_skybox(self, name, mio0, pos, size):
        base = os.path.basename(name)[: -len(".png")]
        ntiles = (size - 80 * 4) // 0x800
        idx = self.add_asset(name, mio0, pos, size, 0x800)
        tiles = []
        for t in range(ntiles):
            tiles.append(
                "ALIGNED8 static const Texture %s_skybox_texture_%05X[] = {\n%s};\n"
                % (base, t * 0x800, placeholder_initializer(idx, t * 0x800, 0x800))
            )
        # The pointer list is rebuilt at runtime from the ROM table.  Until then it
        # points every slot at the first tile.
        text = '#include "types.h"\n#include "droid/assets.h"\n\n' + "\n".join(tiles)
        text += "static const Texture *const %s_tiles[] = {\n" % base
        text += "".join("    %s_skybox_texture_%05X,\n" % (base, t * 0x800) for t in range(ntiles))
        text += "};\n\n"
        text += "const Texture *%s_skybox_ptrlist[80] = {\n" % base
        text += "".join("    %s_skybox_texture_00000,\n" % base for _ in range(80))
        text += "};\n\n"
        text += (
            "DROID_SKYBOX_REGISTER(%s, %d, %s_tiles, %d, %s_skybox_ptrlist)\n"
            % (base, idx, base, ntiles, base)
        )
        write_if_changed(os.path.join(self.out, "bin", base + "_skybox.c"), text)

    def gen_cake(self, name, mio0, pos, size):
        base = os.path.basename(name)[: -len(".png")]
        suffix = "eu_" if base == "cake_eu" else ""
        tile = 80 * 20 * 2
        idx = self.add_asset(name, mio0, pos, size, tile)
        text = ""
        for i in range(size // tile):
            text += "ALIGNED8 static const Texture cake_end_texture_%s%d[] = {\n%s};\n\n" % (
                suffix, i, placeholder_initializer(idx, i * tile, tile))
        write_if_changed(os.path.join(self.out, "levels", "ending", base + ".inc.c"), text)

    # ------------------------------------------------------------------ demos
    def gen_demos(self):
        path = os.path.join(self.repo, "assets", "demo_data.json")
        with open(path) as f:
            descr = json.loads(re.sub(r"/\*[\w\W]*?\*/", "", f.read()))
        defines = ["VERSION_" + self.version.upper()]
        ok = lambda it: "ifdef" not in it or any(d in defines for d in it["ifdef"])
        table = [it for it in descr["table"] if ok(it)]
        files = [it for it in descr["demofiles"] if ok(it)]
        sdef = ["u32 numEntries;", "const void *addrPlaceholder;",
                "struct OffsetSizePair entries[%d];" % len(table)]
        sobj = ["%d," % len(table), "NULL,", "{"]
        for it in table:
            size = "sizeof(gDemoInputs.%s)" % it["demofile"]
            if "extraSize" in it:
                size += " + %d" % it["extraSize"]
            sobj.append("{offsetof(struct DemoInputsObj, %s), %s}," % (it["demofile"], size))
        sobj.append("},")
        for it in files:
            name = "assets/demos/%s.bin" % it["name"]
            mio0, pos, size = self.asset_location(name)
            idx = self.add_asset(name, mio0, pos, size)
            sdef.append("u8 %s[%d];" % (it["name"], size))
            sobj.append("{" + placeholder_initializer(idx, 0, size) + "},")
        text = '#include "game/memory.h"\n#include <stddef.h>\n\nstruct DemoInputsObj {\n'
        text += "\n".join(sdef) + "\n} gDemoInputs = {\n" + "\n".join(sobj) + "\n};\n"
        write_if_changed(os.path.join(self.out, "assets", "demo_data.c"), text)

    # ------------------------------------------------------------------ sound
    def gen_sound_table(self):
        """Emit ROM offsets of the sound blobs so the runtime can locate them."""
        v = self.version
        ctl = self.asset_map["@sound ctl " + v]
        tbl = self.asset_map["@sound tbl " + v]
        seqs = []
        for name in sorted(self.asset_map):
            if name.endswith(".m64"):
                loc = self.asset_location(name)
                if loc is not None:
                    seqs.append((name, loc[1], loc[2]))
        text = "/* generated by gen_assets.py */\n#include \"droid/assets.h\"\n\n"
        text += "const struct DroidSoundLayout gDroidSoundLayout = {\n"
        text += "    %d, %d, %d, %d,\n" % (ctl[-1][v][0], ctl[0], tbl[-1][v][0], tbl[0])
        first = min(s[1] for s in seqs)
        last = max(s[1] + s[2] for s in seqs)
        text += "    %d, %d, %d\n};\n" % (first, last, len(seqs))
        return text

    # ------------------------------------------------------------------ text
    def cpp(self, src, extra=()):
        args = [self.cc, "-E", "-P", "-x", "c", "-Wno-trigraphs", "-D_LANGUAGE_ASSEMBLY",
                "-DVERSION_" + self.version.upper(), "-DNON_MATCHING", "-DAVOID_UB",
                "-I", os.path.join(self.repo, "include"), "-I", self.out,
                "-I", os.path.join(self.out, "include"), "-I", self.repo] + list(extra) + [src]
        return subprocess.check_output(args).decode()

    def textconv_run(self, charmap, src_text, out):
        os.makedirs(os.path.dirname(out), exist_ok=True)
        p = subprocess.run([self.textconv, charmap, "-", out], input=src_text.encode())
        if p.returncode != 0:
            sys.exit("textconv failed for " + out)

    def gen_text(self):
        r, o, v = self.repo, self.out, self.version
        charmap = os.path.join(o, "charmap.txt")
        write_if_changed(charmap, self.cpp(os.path.join(r, "charmap.txt")))
        charmap_dbg = os.path.join(o, "charmap.debug.txt")
        write_if_changed(charmap_dbg, self.cpp(os.path.join(r, "charmap.txt"), ["-DCHARMAP_DEBUG"]))
        os.makedirs(os.path.join(o, "include"), exist_ok=True)
        subprocess.check_call([self.textconv, charmap, os.path.join(r, "include/text_strings.h.in"),
                               os.path.join(o, "include/text_strings.h")])
        subprocess.check_call([self.textconv, os.path.join(r, "charmap_menu.txt"),
                               os.path.join(r, "include/text_menu_strings.h.in"),
                               os.path.join(o, "include/text_menu_strings.h")])
        tdir = os.path.join(r, "text", v)
        self.textconv_run(charmap, self.cpp(os.path.join(r, "text/define_courses.inc.c"), ["-I", tdir]),
                          os.path.join(o, "text", v, "define_courses.inc.c"))
        self.textconv_run(charmap, self.cpp(os.path.join(r, "text/define_text.inc.c"), ["-I", tdir]),
                          os.path.join(o, "text", v, "define_text.inc.c"))
        self.textconv_run(charmap_dbg, self.cpp(os.path.join(r, "text/debug_text.inc.c")),
                          os.path.join(o, "text", "debug_text.raw.inc.c"))
        hdr = self.cpp(os.path.join(r, "levels/level_headers.h.in"), ["-I", r])
        lines = ['#include "%s"' % l.strip() for l in hdr.splitlines() if l.strip()]
        write_if_changed(os.path.join(o, "include", "level_headers.h"), "\n".join(lines) + "\n")

    def gen_anims(self):
        txt = subprocess.check_output([sys.executable, os.path.join(self.repo, "tools/mario_anims_converter.py")],
                                      cwd=self.repo).decode()
        write_if_changed(os.path.join(self.out, "assets", "mario_anim_data.c"), txt)

    # ------------------------------------------------------------------ table
    def gen_table(self, sound_text):
        text = "/* generated by gen_assets.py - ROM locations of every runtime asset */\n"
        text += '#include "droid/assets.h"\n\n'
        text += "const struct DroidAssetLoc gDroidAssetTable[] = {\n"
        for name, mio0, pos, size, chunk in self.assets:
            text += "    { %d, %d, %d, %d }, /* %s */\n" % (mio0, pos, size, chunk, name)
        text += "};\nconst int gDroidAssetCount = %d;\n\n" % len(self.assets)
        text += sound_text
        write_if_changed(os.path.join(self.out, "droid_asset_table.c"), text)

    def run(self):
        self.gen_text()
        self.gen_anims()
        self.gen_textures()
        self.gen_demos()
        self.gen_table(self.gen_sound_table())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repo", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--version", default="us")
    ap.add_argument("--cc", default="clang")
    ap.add_argument("--textconv", required=True)
    a = ap.parse_args()
    Generator(os.path.abspath(a.repo), os.path.abspath(a.out), a.version, a.cc, a.textconv).run()
    write_if_changed(os.path.join(a.out, "stamp"), "ok\n")


if __name__ == "__main__":
    main()
