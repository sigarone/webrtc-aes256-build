#!/usr/bin/env python3
"""package-windows.py - stage the Windows x64 M150 artifacts.

usage: package-windows.py <webrtc_src> <build_dir> <stage_dir> <out_dir> [--libcxx]
                          [--companion <gn-label> ...]

  <webrtc_src>  the patched checkout (headers are taken from it)
  <build_dir>   the GN output dir, e.g. <src>/out/win-x64 (holds obj/webrtc.lib)
  <stage_dir>   receives webrtc.lib + include/ (what m150/gates.sh windows scans)
  <out_dir>     receives the release files: webrtc.lib, webrtc-headers.zip and,
                with --libcxx, libcxx.lib
                (build-flags.json / BUILDINFO.json / PINS.txt / SHA256SUMS are
                added by the workflow)
  --libcxx      the library was built against Chromium's libc++ (GN default on
                Windows with clang-cl). webrtc.lib does NOT carry the libc++
                runtime objects (they are a GN source_set that only executables
                pull in), so a consumer cannot link without them: this flag
                merges the objects of //buildtools/third_party/libc++:libc++
                (and its llvm-libc-shared dep) into libcxx.lib and adds the
                libc++ headers + __config_site to webrtc-headers.zip.
                The caller must have built that GN target in <build_dir>.
  --companion   a GN label (dir:name or //dir:name) of a library target that the
                `webrtc` target does not depend on, but that the shipped library
                must carry. Repeatable. The workflow lists the labels once
                (COMPANION_TARGETS), builds them next to `webrtc` and passes the
                same list here. Every object the target produced
                (obj/<dir>/<name>/*.obj) is merged into webrtc.lib, unless the
                library already holds it. A label that produced no object, or
                an object that looks like test code, stops the packaging.

webrtc.lib is the `webrtc` rtc_static_library (complete_static_lib = true: it
already contains BoringSSL, Opus, abseil, libyuv, ... - one file to link) and
therefore exactly the objects of the targets the `webrtc` target depends on.
Code of the series that lives in a target nothing under `webrtc` depends on (the
frame cryptor, the presealed audio relay, the stand-alone Opus codec: on the
phones the SDK targets pull them in) is not in it; those targets are the
companions. Their own .lib files are thin archives, which lib.exe cannot read,
so their object files are merged, with the MSVC lib.exe.
The header tree is the public include set a native client needs: WebRTC's own
api/, rtc_base/, modules/, ... plus abseil, libyuv and BoringSSL headers.
No absolute paths, timestamps or runner data are written into the archive.
"""
import glob
import os
import re
import shutil
import subprocess
import sys
import zipfile

ROOT_DIRS = ["api", "audio", "call", "common_audio", "common_video", "logging",
             "media", "modules", "p2p", "pc", "rtc_base", "system_wrappers", "video"]
THIRD_PARTY = ["third_party/abseil-cpp/absl", "third_party/libyuv/include",
               "third_party/boringssl/src/include"]
EXTS = (".h", ".hpp", ".inc")


LIBCXX_OBJ_DIRS = ["obj/buildtools/third_party/libc++/libc++",
                   "obj/third_party/llvm-libc/llvm-libc-shared"]
LIBCXX_REQUIRED_OBJS = ["string.obj", "locale.obj", "ios.obj", "thread.obj",
                        "hash.obj", "memory.obj", "mutex.obj"]
LIBCXX_HEADER_DIR = "third_party/libc++/src/include"
LIBCXX_CONFIG_DIR = "buildtools/third_party/libc++"
LIBCXX_CONFIG_FILES = ["__config_site", "__assertion_handler"]


# A GN label of a companion target: [//]<dir>:<name>, plain segments only (the label
# comes from the workflow file, but it ends up in a path below <build_dir>/obj).
SEG = r"[A-Za-z0-9_][A-Za-z0-9_.+-]*"
COMPANION_RE = re.compile(r"(?://)?(%s(?:/%s)*):(%s)" % (SEG, SEG, SEG))
# Objects that must never ride along in the shipped library: test, mock-support and
# fuzzer code. GN puts an object at obj/<dir>/<target>/<source>.obj, so the check is
# on the path segments and on the file name.
TESTISH_SEGMENTS = {"test", "testing", "fuzzers", "fuzz"}
TESTISH_NAME_RE = re.compile(r"(unittest|_test\.obj$|^test_|fuzzer)")


def parse_companion(label):
    m = COMPANION_RE.fullmatch(label)
    if not m or any(p in ("..", ".") for p in m.group(1).split("/")):
        print("::error::package-windows: not a GN label of the form dir:name: %r" % label, file=sys.stderr)
        sys.exit(1)
    return m.group(1), m.group(2)


def companion_objects(build, label):
    """The object files GN built for one target, as paths relative to <build>
    (forward slashes, sorted). GN writes the objects of //dir:name to
    obj/dir/name/<source>.obj, one flat directory per target, and both the
    frame cryptor and the stand-alone codec of the Windows build show it."""
    d, name = parse_companion(label)
    rel_dir = "obj/" + d + "/" + name
    top = os.path.join(build, *rel_dir.split("/"))
    found = []
    if os.path.isdir(top):
        found = sorted(f for f in os.listdir(top) if f.endswith(".obj") and os.path.isfile(os.path.join(top, f)))
    if not found:
        print("::error::package-windows: no object under %s for %s - was the target built in %s "
              "(autoninja ... %s)?" % (rel_dir, label, build, d + ":" + name), file=sys.stderr)
        sys.exit(1)
    objs = []
    for f in found:
        rel = rel_dir + "/" + f
        if TESTISH_NAME_RE.search(f) or TESTISH_SEGMENTS & set(rel.split("/")[:-1]):
            print("::error::package-windows: %s looks like test code, it does not go into the library" % rel,
                  file=sys.stderr)
            sys.exit(1)
        objs.append(rel)
    return objs


def member_keys(names):
    """Every path suffix of every archive member name ('a/b/c.obj' -> 'a/b/c.obj',
    'b/c.obj', 'c.obj'), so that a relative object path is found whether lib.exe
    stored the path as given, an absolute one or only the file name."""
    keys = set()
    for n in names:
        parts = n.replace("\\", "/").split("/")
        for i in range(len(parts)):
            keys.add("/".join(parts[i:]).lower())
    return keys


def list_members(lib_exe, lib):
    """Member names of an archive (lib.exe /LIST), or None when the tool cannot
    list it. Used to skip an object the library already holds and for the report
    of what the library leaves out: never a reason to fail the packaging."""
    try:
        r = subprocess.run([lib_exe, "/nologo", "/LIST", lib], capture_output=True, text=True, errors="replace")
    except OSError:
        return None
    if r.returncode != 0:
        return None
    return [l.strip() for l in r.stdout.splitlines() if l.strip()]


def built_objects(build):
    """Every object file under <build>/obj (relative, forward slashes), except the
    libc++ runtime, which ships as its own library."""
    skip = tuple(d + "/" for d in LIBCXX_OBJ_DIRS)
    out = []
    top = os.path.join(build, "obj")
    for dp, dn, fn in os.walk(top):
        dn.sort()
        for f in sorted(fn):
            if f.endswith(".obj"):
                rel = os.path.relpath(os.path.join(dp, f), build).replace(os.sep, "/")
                if not rel.startswith(skip):
                    out.append(rel)
    return out


def msvc_lib_exe():
    # Chromium's clang package has no llvm-lib.exe, and lld-link /lib
    # crashes on this archive, so use the MSVC lib.exe of the runner's
    # Visual Studio (the same tool the build itself uses for LIB steps).
    vs = os.environ.get("GYP_MSVS_OVERRIDE_PATH", "C:/Program Files/Microsoft Visual Studio/2022/Enterprise")
    cands = sorted(glob.glob(os.path.join(vs, "VC", "Tools", "MSVC", "*", "bin", "Hostx64", "x64", "lib.exe")))
    if not cands:
        print("::error::package-windows: no MSVC lib.exe under %s" % vs, file=sys.stderr)
        sys.exit(1)
    return cands[-1]


def libcxx_objects(build):
    objs = []
    for sub in LIBCXX_OBJ_DIRS:
        top = os.path.join(build, sub)
        if not os.path.isdir(top):
            continue
        for dp, dn, fn in os.walk(top):
            dn.sort()
            for f in sorted(fn):
                if f.endswith(".obj"):
                    objs.append(os.path.join(dp, f))
    names = {os.path.basename(o) for o in objs}
    missing = [n for n in LIBCXX_REQUIRED_OBJS if n not in names]
    if len(objs) < 40 or missing:
        print("::error::package-windows: libc++ objects incomplete (%d found, missing %s) - "
              "was //buildtools/third_party/libc++:libc++ built?" % (len(objs), missing), file=sys.stderr)
        sys.exit(1)
    return objs


def libcxx_headers(src):
    files = []
    top = os.path.join(src, LIBCXX_HEADER_DIR)
    if not os.path.isdir(top):
        print("::error::package-windows: %s missing" % LIBCXX_HEADER_DIR, file=sys.stderr)
        sys.exit(1)
    for dp, dn, fn in os.walk(top):
        dn.sort()
        for f in sorted(fn):
            files.append(os.path.relpath(os.path.join(dp, f), src).replace(os.sep, "/"))
    for f in LIBCXX_CONFIG_FILES:
        rel = LIBCXX_CONFIG_DIR + "/" + f
        if not os.path.isfile(os.path.join(src, rel)):
            print("::error::package-windows: %s missing" % rel, file=sys.stderr)
            sys.exit(1)
        files.append(rel)
    if len(files) < 500:
        print("::error::package-windows: only %d libc++ header files" % len(files), file=sys.stderr)
        sys.exit(1)
    return sorted(files)


def want(rel):
    parts = rel.split("/")
    if any(p in ("test", "testing", "fuzzers") for p in parts[:-1]):
        return False
    base = parts[-1]
    return base.endswith(EXTS) and "_unittest" not in base and "_fuzzer" not in base


def collect(src):
    files = []
    for d in ROOT_DIRS + THIRD_PARTY:
        top = os.path.join(src, d)
        if not os.path.isdir(top):
            if d in ROOT_DIRS:
                print("::error::package-windows: missing header dir %s" % d, file=sys.stderr)
                sys.exit(1)
            continue
        for dp, dn, fn in os.walk(top):
            dn.sort()
            for f in sorted(fn):
                rel = os.path.relpath(os.path.join(dp, f), src).replace(os.sep, "/")
                if want(rel):
                    files.append(rel)
    return sorted(files)


INCLUDE_RE = re.compile(rb'^[ 	]*#[ 	]*include[ 	]+"([^"]+)"', re.M)


def close_headers(src, files):
    """Add every in-tree header the packaged headers (transitively) include
    but the directory walk did not carry (for example sdk/objc/base/
    RTCMacros.h, pulled in by api/audio/audio_device.h). Includes that resolve
    only through a third_party include dir (absl/, libyuv/, openssl/, ...) are
    covered by the directory walk; other third_party/ paths are reported, not
    added."""
    have = set(files)
    work = list(files)
    added = []
    third = set()
    while work:
        rel = work.pop()
        try:
            with open(os.path.join(src, rel), "rb") as fh:
                data = fh.read()
        except OSError:
            continue
        here = os.path.dirname(rel)
        for m in INCLUDE_RE.finditer(data):
            inc = m.group(1).decode("utf-8", "replace")
            if inc in have:
                continue
            cands = [inc]
            if here:
                cands.append(here + "/" + inc)
            for c in cands:
                c = os.path.normpath(c).replace(os.sep, "/")
                if c in have:
                    break
                if not c.endswith(EXTS):
                    continue
                if any(part in ("test", "testing", "fuzzers") for part in c.split("/")[:-1]):
                    continue
                if c.startswith("third_party/"):
                    if os.path.isfile(os.path.join(src, c)):
                        third.add(c.split("/")[1])
                    continue
                if os.path.isfile(os.path.join(src, c)):
                    have.add(c)
                    work.append(c)
                    added.append(c)
                    break
    print("package-windows: header closure added %d file(s); third_party dirs referenced but not shipped: %s"
          % (len(added), sorted(third)))
    for a in sorted(added)[:60]:
        print("  + " + a)
    return sorted(have)


def merge_companions(build, lib, labels):
    """Merge the objects of the companion targets into a copy of <lib>; returns the
    path of the library to ship. Every object that is already a member of <lib> is
    left out (it would only be a second definition of the same symbols)."""
    lib_exe = msvc_lib_exe()
    members = list_members(lib_exe, lib)
    keys = member_keys(members) if members else None
    if keys is None:
        print("package-windows: note: lib.exe could not list %s; every companion object is merged" % lib)
    todo, present, seen = [], [], set()
    for label in labels:
        got = companion_objects(build, label)
        print("package-windows: companion %s: %d object(s): %s" % (label, len(got), ", ".join(os.path.basename(g) for g in got)))
        for rel in got:
            if rel in seen:
                continue
            seen.add(rel)
            (present if keys is not None and rel.lower() in keys else todo).append(rel)
    if present:
        print("package-windows: %d companion object(s) are already in the library, not merged again: %s"
              % (len(present), ", ".join(present)))
    if todo:
        merged = os.path.join(build, "obj", "webrtc-merged.lib")
        rsp = os.path.join(build, "obj", "webrtc-merged.rsp")
        with open(rsp, "w", encoding="utf-8") as f:
            for item in [lib] + [os.path.join(build, *t.split("/")) for t in todo]:
                f.write('"%s"\n' % item)
        subprocess.run([lib_exe, "/nologo", "/OUT:" + merged, "@" + rsp], check=True)
        if os.path.getsize(merged) <= os.path.getsize(lib):
            print("::error::package-windows: the merged library (%d bytes) is not larger than webrtc.lib (%d bytes)"
                  % (os.path.getsize(merged), os.path.getsize(lib)), file=sys.stderr)
            sys.exit(1)
        print("package-windows: merged %d companion object(s) into webrtc.lib: %s" % (len(todo), ", ".join(todo)))
        lib = merged
    report_left_out(build, lib_exe, lib, todo + present)
    return lib


def report_left_out(build, lib_exe, lib, companions):
    """Information only: the objects GN built under obj/ that the shipped library does
    not hold (a library the `webrtc` target does not reach and that nobody listed as a
    companion). The gates decide what must be in the library; this line says what
    else was left out, so a new target of the series shows up in the log of the run
    that first builds it."""
    members = list_members(lib_exe, lib)
    if not members or len(members) < 1000:
        print("package-windows: note: the merged library could not be listed, no report of left-out objects")
        return
    keys = member_keys(members)
    built = built_objects(build)
    left = [o for o in built if o.lower() not in keys]
    if built and len(left) * 2 > len(built):
        print("package-windows: note: the archive member names carry no build path, no report of left-out objects")
        return
    print("package-windows: %d of %d object(s) built under obj/ are not members of the shipped library%s"
          % (len(left), len(built), "" if not left else ":"))
    for o in left[:60]:
        print("  - " + o)
    if len(left) > 60:
        print("  ... and %d more" % (len(left) - 60))


def parse_args(argv):
    """(positional, want_libcxx, companions) or None on a usage error."""
    pos, companions, want_libcxx = [], [], False
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == "--libcxx":
            want_libcxx = True
        elif a == "--companion":
            if i + 1 >= len(argv):
                return None
            companions.append(argv[i + 1])
            i += 1
        elif a.startswith("--"):
            return None
        else:
            pos.append(a)
        i += 1
    if len(pos) != 4:
        return None
    return pos, want_libcxx, companions


def main():
    parsed = parse_args(sys.argv[1:])
    if parsed is None:
        print(__doc__, file=sys.stderr)
        return 2
    (src, build, stage, out), want_libcxx, companions = parsed
    for c in companions:
        parse_companion(c)
    lib = os.path.join(build, "obj", "webrtc.lib")
    if not os.path.isfile(lib) or os.path.getsize(lib) < 10_000_000:
        print("::error::package-windows: %s missing or implausibly small" % lib, file=sys.stderr)
        return 1
    if companions:
        lib = merge_companions(build, lib, companions)
    cxx_lib = None
    if want_libcxx:
        objs = libcxx_objects(build)
        cxx_lib = os.path.join(build, "obj", "libcxx.lib")
        rsp = os.path.join(build, "obj", "libcxx.rsp")
        with open(rsp, "w", encoding="utf-8") as f:
            for o in objs:
                f.write('"%s"\n' % o)
        subprocess.run([msvc_lib_exe(), "/nologo", "/OUT:" + cxx_lib, "@" + rsp], check=True)
        print("package-windows: libcxx.lib %d bytes from %d objects" % (os.path.getsize(cxx_lib), len(objs)))
    files = close_headers(src, collect(src))
    cxx_files = libcxx_headers(src) if want_libcxx else []
    if len(files) < 1000:
        print("::error::package-windows: only %d headers found - wrong checkout?" % len(files), file=sys.stderr)
        return 1
    os.makedirs(stage, exist_ok=True)
    os.makedirs(out, exist_ok=True)
    # NB: the file name is webrtc.lib whether or not extras were merged in.
    shutil.copyfile(lib, os.path.join(stage, "webrtc.lib"))
    shutil.copyfile(lib, os.path.join(out, "webrtc.lib"))
    if cxx_lib:
        shutil.copyfile(cxx_lib, os.path.join(stage, "libcxx.lib"))
        shutil.copyfile(cxx_lib, os.path.join(out, "libcxx.lib"))
    inc = os.path.join(stage, "include")
    zpath = os.path.join(out, "webrtc-headers.zip")
    with zipfile.ZipFile(zpath, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        for rel in files:
            dst = os.path.join(inc, rel)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil.copyfile(os.path.join(src, rel), dst)
            zi = zipfile.ZipInfo("include/" + rel, date_time=(2026, 1, 1, 0, 0, 0))
            zi.compress_type = zipfile.ZIP_DEFLATED
            zi.external_attr = 0o644 << 16
            with open(os.path.join(src, rel), "rb") as fh:
                zf.writestr(zi, fh.read())
        # Chromium's libc++ headers (no file extension, so collect() cannot
        # see them) and the two config files of the checkout. Zip only:
        # nothing in the gates reads them, so they are not staged.
        for rel in cxx_files:
            zi = zipfile.ZipInfo("include/" + rel, date_time=(2026, 1, 1, 0, 0, 0))
            zi.compress_type = zipfile.ZIP_DEFLATED
            zi.external_attr = 0o644 << 16
            with open(os.path.join(src, rel), "rb") as fh:
                zf.writestr(zi, fh.read())
    print("package-windows: webrtc.lib %d bytes, %d headers (+%d libc++), zip %d bytes" %
          (os.path.getsize(lib), len(files), len(cxx_files), os.path.getsize(zpath)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
