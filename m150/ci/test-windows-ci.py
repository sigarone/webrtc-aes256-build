#!/usr/bin/env python3
"""test-windows-ci.py - tests for the Windows release CI that need no build.

  python3 m150/ci/test-windows-ci.py

Pure Python (standard library only) plus bash for the two workflow steps that
are shell. Run by .github/workflows/test-windows-ci.yml on every pull request
and push to main that touches these files (a few seconds on a hosted runner).

1. link-smoke.py validate_flags: build-flags.json is data produced by an earlier
   job, so every path and token that reaches a command line or os.path.join is
   validated. The real published file must pass; hostile values (an escape
   through "//", "..", "." or an empty segment, a drive letter, a leading
   "-", "+", "/" or "@") must not.
2. build-m150-windows.yml, step "Refuse publish=true from any ref but main"
   (precheck): extracted from the workflow and run with bash against every
   combination of publish and ref.
3. build-m150-windows.yml, step "The release is exactly the 6 expected files plus
   SHA256SUMS" (publish): extracted from the workflow and run with bash against
   synthetic out/ directories.

4. package-windows.py: the companion labels, the objects taken from a target's GN
   output directory, the merge (with a stand-in for the MSVC lib.exe), the guards
   (no object for a label, test code, an object the library already holds) and
   the whole of main() on a synthetic tree; and the wiring: the workflow lists the
   companion targets once, builds and packages that same list, and every library
   target the series adds to the engine tree is either a companion or declared to be
   inside the `webrtc` target's closure.
5. link-smoke.py / build-flags.json: the optimising link options of the contract.

The two shell tests run the REAL step text taken from the workflow file, so a
step that is removed, renamed or weakened fails here.
"""
import contextlib
import hashlib
import importlib.util
import io
import ntpath
import os
import posixpath
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
M150 = os.path.normpath(os.path.join(HERE, ".."))
WORKFLOW = os.path.join(HERE, "..", "..", ".github", "workflows", "build-m150-windows.yml")


def load_link_smoke():
    spec = importlib.util.spec_from_file_location("link_smoke", os.path.join(HERE, "link-smoke.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


LS = load_link_smoke()


def load_package_windows():
    spec = importlib.util.spec_from_file_location("package_windows", os.path.join(HERE, "package-windows.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


PW = load_package_windows()


# --------------------------------------------------------------------------
# 1. link-smoke.py validators
# --------------------------------------------------------------------------

def good_flags():
    """The shape and values of the published build-flags.json (release
    webrtc-windows-m150-a256-dplc-10): include dirs, flags, libs exactly as
    released."""
    return {
        "schema": "qaudion-webrtc-buildflags/1",
        "compile": {
            "defines": ["QAUDION_TRANSPORT_STRICT=1", "WEBRTC_WIN", "NOMINMAX", "_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE"],
            "include_dirs": ["../..", "gen", "../../buildtools/third_party/libc++",
                             "../../third_party/abseil-cpp", "../../third_party/perfetto/include",
                             "gen/third_party/perfetto/build_config", "gen/third_party/perfetto",
                             "../../third_party/libyuv/include",
                             "../../third_party/libc++/src/include",
                             "../../third_party/boringssl/src/include"],
            "flags": ["-fcomplete-member-pointers", "/utf-8", "/Zc:twoPhase", "-fmsc-version=1934",
                      "-m64", "-msse3", "/Zc:inline", "/MT", "/std:c++20"],
            "header_root": "include",
        },
        "link": {
            "compiler_rt_builtins": "lib/clang/23/lib/windows/clang_rt.builtins-x86_64.lib",
            "default_libs": ["libcpmt.lib"],
            "opt_flags": ["/OPT:REF", "/OPT:ICF"],
            "static_libs": ["webrtc.lib", "libcxx.lib"],
            "system_libs": ["crypt32.lib", "iphlpapi.lib", "secur32.lib", "winmm.lib", "dmoguids.lib",
                            "wmcodecdspuuid.lib", "amstrmid.lib", "msdmo.lib", "oleaut32.lib",
                            "ole32.lib", "strmiids.lib", "user32.lib", "bcrypt.lib", "d3d11.lib",
                            "dxgi.lib", "shcore.lib", "dwmapi.lib"],
        },
        "abi": {"stl": "libc++"},
        "toolchain": {
            "clang_package_url": "https://commondatastorage.googleapis.com/chromium-browser-clang/Win/clang-llvmorg-23-init-1234-gabcdef01-1.tar.xz",
            "clang_package_sha256": "0" * 64,
        },
    }


def validate(flags):
    """validate_flags(flags) -> None when accepted, the die() message when not."""
    err = io.StringIO()
    with contextlib.redirect_stderr(err):
        try:
            LS.validate_flags(flags)
        except SystemExit as e:
            assert e.code == 1, "die() must exit 1, got %r" % (e.code,)
            return err.getvalue()
    return None


# Hostile or malformed include dirs. Every one was accepted, or could be
# turned into an absolute path by os.path.join on Windows, before the
# segment-based validation (the first one is the finding itself).
HOSTILE_INCLUDE_DIRS = [
    "../..//Windows/System32",        # empty segment: join() restarts at an absolute path
    "../..//",
    "../../",                         # trailing empty segment
    "../../a/",
    "../../a//b",
    "../../.",                        # "." segment
    "../../a/./b",
    "../../..",                       # a third ".."
    "../../../etc",
    "../../a/../..",                  # ".." after the leading pair
    "../../a/..",
    "../..\\Windows",                 # backslash
    "../../a\\b",
    "../../C:/Windows",               # drive letter / NTFS stream
    "../../C:",
    "../../a:b",
    "../../-x",                       # leading "-" / "+" / "@"
    "../../+x",
    "../../@rsp",
    "../../a/-x",
    "../../a b",                      # space
    "../../a\"b",                     # quote (the path ends up inside -I"...")
    "../..\n",                        # newline (a regex $ would let it through)
    "../../a\nb",
    "..",
    "../",
    "../x",
    ".",
    "./gen",
    "gen/",
    "gen//x",
    "gen/../x",
    "gen/..",
    "gen/./x",
    "gen/x/",
    "gen\\x",
    "gen/C:/x",
    "gen/-x",
    "/",
    "/abs",
    "//host/share",
    "/../..",
    "C:/x",
    "C:\\x",
    "@file",
    "-I/x",
    "",
    "other/dir",
    None,
    7,
]

HOSTILE_LIBS = [
    "-foo.lib",                       # "-" / "+" lead: a linker option, not a file
    "+foo.lib",
    "/FORCE.lib",
    "/LIBPATH:C:/x.lib",
    "@x.lib",
    ".lib",
    "..lib",
    ".foo.lib",
    "foo",                            # not a .lib
    "foo.lib\n",
    "foo.lib ",
    " foo.lib",
    "a/b.lib",                        # a path, not a file name
    "../b.lib",
    "/abs.lib",
    "//host/b.lib",
    "C:/b.lib",
    "C:b.lib",
    "a\\b.lib",
    "a b.lib",
    "",
    None,
    7,
]

# header_root and link.compiler_rt_builtins go through safe_rel
HOSTILE_REL_PATHS = [
    "..", "../x", "x/..", "x/../y", ".", "./x", "x/.", "x/./y", "x//y", "x/", "/x", "//x", "//", "",
    "C:/x", "C:x", "x\\y", "-x", "+x", "@x", "x/-y", " x", "x ", "x\n", "x\ny", None, 7,
]


class LinkSmokeValidation(unittest.TestCase):
    def test_published_flags_are_accepted(self):
        self.assertIsNone(validate(good_flags()))

    def test_real_published_file_is_accepted(self):
        """Optional: BUILD_FLAGS_JSON=<path of a downloaded build-flags.json>."""
        path = os.environ.get("BUILD_FLAGS_JSON")
        if not path:
            self.skipTest("BUILD_FLAGS_JSON not set")
        import json
        with open(path, encoding="utf-8") as f:
            self.assertIsNone(validate(json.load(f)))

    def test_include_dir_predicate(self):
        for d in good_flags()["compile"]["include_dirs"]:
            self.assertTrue(LS.is_include_dir(d), d)
        for d in HOSTILE_INCLUDE_DIRS:
            self.assertFalse(LS.is_include_dir(d), repr(d))

    def test_lib_regex(self):
        for l in ("webrtc.lib", "libcxx.lib", "kernel32.lib", "Advapi32.lib", "libc++.lib", "a-b_c.d+e.lib", "_x.lib", "1.lib"):
            self.assertTrue(LS.LIB_RE.fullmatch(l), l)
        for l in HOSTILE_LIBS:
            self.assertFalse(isinstance(l, str) and LS.LIB_RE.fullmatch(l), repr(l))

    def test_rel_path_predicate(self):
        for p in ("include", "lib/clang/23/lib/windows/clang_rt.builtins-x86_64.lib", "a/b-c/d.e+f", "x"):
            self.assertTrue(LS.is_plain_rel_path(p), p)
        for p in HOSTILE_REL_PATHS:
            self.assertFalse(LS.is_plain_rel_path(p), repr(p))

    def test_validate_flags_rejects_each_hostile_include_dir(self):
        for d in HOSTILE_INCLUDE_DIRS:
            f = good_flags()
            f["compile"]["include_dirs"].append(d)
            msg = validate(f)
            self.assertIsNotNone(msg, "include dir accepted: %r" % (d,))
            self.assertIn("include dir", msg)

    def test_validate_flags_rejects_each_hostile_lib(self):
        for l in HOSTILE_LIBS:
            for key in ("system_libs", "static_libs", "default_libs"):
                f = good_flags()
                f["link"][key].append(l)
                msg = validate(f)
                self.assertIsNotNone(msg, "%s accepted: %r" % (key, l))
                self.assertIn("lib", msg)

    def test_validate_flags_rejects_each_hostile_relative_path(self):
        for p in HOSTILE_REL_PATHS:
            f = good_flags()
            f["compile"]["header_root"] = p
            self.assertIsNotNone(validate(f), "header_root accepted: %r" % (p,))
            # the same hostile path as the directory part of the builtins library
            f = good_flags()
            f["link"]["compiler_rt_builtins"] = (p + "/clang_rt.builtins-x86_64.lib") if isinstance(p, str) else p
            self.assertIsNotNone(validate(f), "compiler_rt_builtins accepted: %r" % (f["link"]["compiler_rt_builtins"],))

    def test_the_finding_itself(self):
        """../..//Windows/System32 as an include dir, named explicitly."""
        f = good_flags()
        f["compile"]["include_dirs"] = ["../..//Windows/System32"]
        self.assertIn("include dir", validate(f) or "")

    def test_accepted_dirs_stay_inside_the_header_root(self):
        """main() joins d[len('../../'):] to the unpacked header root. For every
        accepted include dir that join must stay inside the root on Windows
        (ntpath) and POSIX, whatever the host running the test."""
        for mod, root in ((ntpath, "C:\\smoke\\hdr\\include"), (posixpath, "/smoke/hdr/include")):
            for d in good_flags()["compile"]["include_dirs"]:
                if not d.startswith("../../"):
                    continue
                p = mod.normpath(mod.join(root, d[len("../../"):]))
                self.assertTrue(p == root or p.startswith(root + mod.sep), (mod.__name__, d, p))
        # and the hostile one escapes, which is why it must be rejected before the join
        p = ntpath.normpath(ntpath.join("C:\\smoke\\hdr\\include", "../..//Windows/System32"[len("../../"):]))
        self.assertFalse(p.startswith("C:\\smoke\\hdr\\include"), p)

    def test_clang_package_still_validated(self):
        f = good_flags()
        f["toolchain"]["clang_package_sha256"] = "0" * 63
        self.assertIsNotNone(validate(f))
        f = good_flags()
        f["toolchain"]["clang_package_url"] = good_flags()["toolchain"]["clang_package_url"] + "\nhttps://evil.example/x"
        self.assertIsNotNone(validate(f))


    def test_opt_flags_are_an_exact_allow_list(self):
        for ok in ([], ["/OPT:REF"], ["/OPT:ICF"], ["/OPT:REF", "/OPT:ICF"]):
            f = good_flags()
            f["link"]["opt_flags"] = ok
            self.assertIsNone(validate(f), ok)
        for bad in ("/FORCE", "/OPT:NOREF", "/OPT:NOICF", "/OPT:ICF ", "/opt:icf", "/OPT:REF\n", "-x", "@x",
                    "/LIBPATH:C:/x", "/OPT:ICF=5", "", None, 7, ["x"]):
            f = good_flags()
            f["link"]["opt_flags"] = ["/OPT:REF", bad]
            msg = validate(f)
            self.assertIsNotNone(msg, "opt flag accepted: %r" % (bad,))
            self.assertIn("link opt flag", msg)
        f = good_flags()
        f["link"]["opt_flags"] = "/OPT:REF"        # a string, not a list: not iterated character by character
        self.assertIsNotNone(validate(f))

    def test_a_file_without_opt_flags_is_still_accepted(self):
        """Releases published before the key existed."""
        f = good_flags()
        del f["link"]["opt_flags"]
        self.assertIsNone(validate(f))


# --------------------------------------------------------------------------
# helpers to run a real workflow step with bash
# --------------------------------------------------------------------------

def read_workflow():
    with open(WORKFLOW, encoding="utf-8", newline="") as f:
        return f.read().replace("\r\n", "\n")


def workflow_steps(text):
    """[(job, step_name, run_script_or_None)] for every step of every job. The
    workflow is regular enough (jobs at 2 spaces, steps at 6, run: | at 8) for
    a line scan; no YAML library needed."""
    out = []
    job = None
    lines = text.split("\n")
    i = 0
    while i < len(lines):
        l = lines[i]
        m = re.match(r"^  ([A-Za-z0-9_-]+):\s*$", l)
        if m and not l.startswith("   "):
            job = m.group(1)
        m = re.match(r"^      - name: (.*)$", l)
        if m:
            name = m.group(1).strip()
            j = i + 1
            run = None
            while j < len(lines) and not re.match(r"^      - ", lines[j]) and (not lines[j].strip() or lines[j].startswith("      ")):
                if lines[j] == "        run: |":
                    body = []
                    k = j + 1
                    while k < len(lines) and (not lines[k].strip() or lines[k].startswith("          ")):
                        body.append(lines[k][10:] if lines[k].strip() else "")
                        k += 1
                    run = "\n".join(body).rstrip("\n") + "\n"
                    j = k
                    continue
                j += 1
            out.append((job, name, run))
            i = j
            continue
        i += 1
    return out


def find_step(job, name_prefix):
    text = read_workflow()
    hits = [(j, n, r) for (j, n, r) in workflow_steps(text) if j == job and n.startswith(name_prefix)]
    if len(hits) != 1:
        raise AssertionError("expected exactly one step %r in job %r of the workflow, found %d" % (name_prefix, job, len(hits)))
    if hits[0][2] is None:
        raise AssertionError("step %r has no run: | block" % name_prefix)
    return hits[0][2]


def find_bash():
    b = shutil.which("bash")
    if not b:
        if os.environ.get("CI"):
            raise AssertionError("bash not found in CI")
        raise unittest.SkipTest("bash not found")
    return b


def run_bash(script, cwd, env_extra):
    """Run the script text exactly as the Actions runner does: bash -e file.sh
    (the step itself sets -euo pipefail)."""
    bash = find_bash()
    env = {k: v for k, v in os.environ.items() if k not in ("IN_PUBLISH", "RUN_REF", "GITHUB_OUTPUT")}
    env.update(env_extra)
    with tempfile.NamedTemporaryFile("w", suffix=".sh", delete=False, newline="\n", encoding="utf-8") as f:
        f.write(script)
        path = f.name
    try:
        return subprocess.run([bash, path], cwd=cwd, env=env, capture_output=True, text=True, timeout=120)
    finally:
        os.unlink(path)


# --------------------------------------------------------------------------
# 2. precheck: publish=true only from main
# --------------------------------------------------------------------------

PRECHECK_STEP = "Refuse publish=true from any ref but main"


class PublishOnlyFromMain(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.script = find_step("precheck", PRECHECK_STEP)

    def run_step(self, publish, ref):
        env = {"RUN_REF": ref}
        if publish is not None:
            env["IN_PUBLISH"] = publish
        with tempfile.TemporaryDirectory() as d:
            r = run_bash(self.script, d, env)
            self.assertEqual(os.listdir(d), [], "the step must not create files (injection?)")
            return r

    def test_publish_true_from_main_passes(self):
        r = self.run_step("true", "refs/heads/main")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_publish_true_from_a_branch_fails(self):
        for ref in ("refs/heads/fix/s0-review-hardening", "refs/heads/feature", "refs/heads/main-2",
                    "refs/heads/mainx", "refs/heads/main/x", "refs/heads/Main", "refs/tags/v1",
                    "refs/pull/13/merge", "main", "", "refs/heads/main ",
                    "refs/heads/$(touch pwned)", "refs/heads/`touch pwned`", "refs/heads/x;touch pwned"):
            r = self.run_step("true", ref)
            self.assertNotEqual(r.returncode, 0, "publish=true accepted from %r" % (ref,))
            self.assertIn("::error::", r.stdout + r.stderr)

    def test_publish_false_passes_from_anywhere(self):
        for ref in ("refs/heads/main", "refs/heads/fix/s0-review-hardening", "refs/tags/v1"):
            r = self.run_step("false", ref)
            self.assertEqual(r.returncode, 0, "publish=false refused on %r: %s" % (ref, r.stdout + r.stderr))

    def test_publish_unset_passes(self):
        """A run that carries no publish input never publishes (the publish job
        needs inputs.publish == 'true'), so there is nothing to refuse."""
        r = self.run_step(None, "refs/heads/fix/x")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        r = self.run_step("", "refs/heads/fix/x")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_publish_must_be_a_boolean(self):
        for v in ("TRUE", "True", "yes", "1", "false ", " true", "true\nfalse", "$(touch pwned)"):
            r = self.run_step(v, "refs/heads/main")
            self.assertNotEqual(r.returncode, 0, "publish=%r accepted" % (v,))

    def test_it_is_wired_to_the_right_inputs(self):
        text = read_workflow()
        self.assertIn("  IN_PUBLISH: ${{ github.event.inputs.publish }}\n", text)
        self.assertIn("  RUN_REF: ${{ github.ref }}\n", text)
        # it is the FIRST step of precheck: it fails in seconds, before anything else
        steps = [(j, n) for (j, n, _r) in workflow_steps(text) if j == "precheck"]
        self.assertTrue(steps and steps[0][1].startswith(PRECHECK_STEP), steps)

    def test_publish_job_still_requires_main(self):
        text = read_workflow()
        m = re.search(r"^    if: (.*needs\.build\.result.*)$", text, re.M)
        self.assertTrue(m)
        self.assertIn("github.ref == 'refs/heads/main'", m.group(1))
        self.assertIn("github.event.inputs.publish == 'true'", m.group(1))

    def test_no_expression_is_interpolated_into_a_run_block(self):
        """The workflow's own rule: inputs and contexts reach the shell only via env."""
        for (job, name, run) in workflow_steps(read_workflow()):
            if run is not None:
                self.assertNotIn("${{", run, "step %r (job %s) interpolates an expression into run:" % (name, job))


# --------------------------------------------------------------------------
# 3. publish: the release is exactly the 6 files plus SHA256SUMS
# --------------------------------------------------------------------------

FILESET_STEP = "The release is exactly the 6 expected files plus SHA256SUMS"
EXPECTED = ["webrtc.lib", "libcxx.lib", "webrtc-headers.zip", "build-flags.json", "BUILDINFO.json", "PINS.txt"]


def make_out(d, files=None, listed=None, binary=True):
    """out/ with the given files (default: the 6) and a SHA256SUMS of real
    hashes for `listed` (default: the files)."""
    files = EXPECTED if files is None else files
    listed = files if listed is None else listed
    for n in files:
        with open(os.path.join(d, n), "wb") as f:
            f.write(("content of " + n).encode())
    lines = []
    for n in listed:
        data = ("content of " + n).encode()
        lines.append("%s %s%s\n" % (hashlib.sha256(data).hexdigest(), "*" if binary else " ", n))
    with open(os.path.join(d, "SHA256SUMS"), "w", newline="\n") as f:
        f.write("".join(lines))


class ReleaseFileSet(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.script = find_step("publish", FILESET_STEP)

    def check(self, **kw):
        extra = kw.pop("extra", None)
        with tempfile.TemporaryDirectory() as d:
            make_out(d, **kw)
            if extra:
                extra(d)
            return run_bash(self.script, d, {})

    def test_exactly_the_expected_set_passes(self):
        r = self.check()
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_text_mode_checksum_lines_pass(self):
        r = self.check(binary=False)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_a_missing_file_fails(self):
        for gone in EXPECTED:
            rest = [n for n in EXPECTED if n != gone]
            # missing and still listed
            self.assertNotEqual(self.check(files=rest, listed=EXPECTED).returncode, 0, "missing+listed " + gone)
            # missing and not listed either: consistent with each other, but not the fixed set
            self.assertNotEqual(self.check(files=rest, listed=rest).returncode, 0, "missing+unlisted " + gone)

    def test_an_extra_file_fails(self):
        # present, not listed
        self.assertNotEqual(self.check(files=EXPECTED + ["extra.bin"], listed=EXPECTED).returncode, 0)
        # present AND listed: out/ and SHA256SUMS agree, the set is still not the fixed one
        r = self.check(files=EXPECTED + ["extra.bin"], listed=EXPECTED + ["extra.bin"])
        self.assertNotEqual(r.returncode, 0, "an extra, checksummed file rode along")
        self.assertIn("::error::", r.stdout + r.stderr)

    def test_a_hidden_file_fails(self):
        self.assertNotEqual(self.check(files=EXPECTED + [".hidden"]).returncode, 0)

    def test_checksums_listing_a_missing_or_extra_file_fails(self):
        self.assertNotEqual(self.check(listed=EXPECTED + ["ghost.bin"]).returncode, 0)
        self.assertNotEqual(self.check(listed=EXPECTED[:-1]).returncode, 0)
        self.assertNotEqual(self.check(listed=EXPECTED + ["SHA256SUMS"]).returncode, 0)

    def test_a_file_listed_twice_fails(self):
        self.assertNotEqual(self.check(listed=EXPECTED + ["PINS.txt"]).returncode, 0)

    def test_a_directory_instead_of_a_file_fails(self):
        def swap(d):
            os.unlink(os.path.join(d, "PINS.txt"))
            os.mkdir(os.path.join(d, "PINS.txt"))
        self.assertNotEqual(self.check(extra=swap).returncode, 0)

    def test_a_subdirectory_fails(self):
        self.assertNotEqual(self.check(extra=lambda d: os.mkdir(os.path.join(d, "sub"))).returncode, 0)

    def test_a_symlink_instead_of_a_file_fails(self):
        def link(d):
            os.unlink(os.path.join(d, "PINS.txt"))
            try:
                os.symlink(os.path.join(d, "BUILDINFO.json"), os.path.join(d, "PINS.txt"))
            except (OSError, NotImplementedError):
                raise unittest.SkipTest("cannot create symlinks here")
        self.assertNotEqual(self.check(extra=link).returncode, 0)

    def test_malformed_checksum_lines_fail(self):
        def mangle(d):
            p = os.path.join(d, "SHA256SUMS")
            with open(p, newline="") as f:
                s = f.read()
            with open(p, "w", newline="") as f:
                f.write(s.replace("*PINS.txt", "*PINS.txt extra"))
        self.assertNotEqual(self.check(extra=mangle).returncode, 0)

    def test_the_step_is_in_the_publish_job_after_the_checksum_check(self):
        names = [n for (j, n, _r) in workflow_steps(read_workflow()) if j == "publish"]
        i = [k for k, n in enumerate(names) if n.startswith("Re-verify SHA256SUMS")]
        j = [k for k, n in enumerate(names) if n.startswith(FILESET_STEP)]
        self.assertTrue(i and j and i[0] < j[0], names)


# --------------------------------------------------------------------------
# 4. package-windows.py
# --------------------------------------------------------------------------

def touch(path, size=0):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        if size:
            f.truncate(size)


def make_build_tree(root, companions=("api/crypto:frame_crypto_transformer", "api/crypto:presealed_audio_relay",
                                      "modules/audio_coding:opus_standalone"), extra=()):
    """A GN output dir: obj/webrtc.lib plus the flat object directory of each companion
    target (obj/<dir>/<name>/<source>.obj, as the Windows build writes them)."""
    for label in companions:
        d, n = label.split(":")
        touch(os.path.join(root, "obj", *d.split("/"), n, n + ".obj"), 100)
    for rel in extra:
        touch(os.path.join(root, *rel.split("/")), 100)
    touch(os.path.join(root, "obj", "webrtc.lib"), 10_000_001)


class FakeLibExe:
    """A stand-in for the MSVC lib.exe: `/LIST <lib>` prints the members the test
    configured for that file, `/OUT:<x> @rsp` checks the response file and writes an
    output a little larger than its first input. Every call is recorded."""

    def __init__(self, members=None, list_rc=0):
        self.members = members if members is not None else []
        self.list_rc = list_rc
        self.calls = []
        self.rsp = {}

    def __call__(self, cmd, **kw):
        self.calls.append(list(cmd))
        args = cmd[2:]
        if args and args[0] == "/LIST":
            return subprocess.CompletedProcess(cmd, self.list_rc,
                                               stdout="\n".join(self.members) + "\n", stderr="")
        out = [a for a in args if a.startswith("/OUT:")][0][len("/OUT:"):]
        rsp = [a for a in args if a.startswith("@")]
        if rsp:
            with open(rsp[0][1:], encoding="utf-8") as f:
                lines = [l.strip().strip('"') for l in f.read().splitlines() if l.strip()]
            self.rsp[out] = lines
            first = lines[0]
        else:
            first = [a for a in args if not a.startswith("/")][0]
        touch(out, os.path.getsize(first) + 4096)
        return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")


class PackageWindowsCompanions(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.build = os.path.join(self._tmp.name, "out")
        self.addCleanup(self._tmp.cleanup)
        self.saved = (PW.msvc_lib_exe, PW.subprocess.run)
        PW.msvc_lib_exe = lambda: "fake-lib.exe"
        self.addCleanup(self.restore)

    def restore(self):
        PW.msvc_lib_exe, PW.subprocess.run = self.saved

    def quiet(self, fn, *a):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            try:
                r = fn(*a)
            except SystemExit as e:
                return ("exit", e.code, out.getvalue() + err.getvalue())
        return ("ok", r, out.getvalue() + err.getvalue())

    def test_labels(self):
        for label, want in (("api/crypto:frame_crypto_transformer", ("api/crypto", "frame_crypto_transformer")),
                            ("//modules/audio_coding:opus_standalone", ("modules/audio_coding", "opus_standalone")),
                            ("a:b", ("a", "b"))):
            self.assertEqual(PW.parse_companion(label), want)
        for bad in ("", ":x", "x:", "x", "//x", "a/../b:c", "a/./b:c", "a//b:c", "/a:b", "a:b:c", "a b:c", "a:b c",
                    "../a:b", "a:-b", "-a:b", "C:/x:y", "a\\b:c", "a:b\n", "a:b;c", "$(x):y"):
            r = self.quiet(PW.parse_companion, bad)
            self.assertEqual(r[0:2], ("exit", 1), repr(bad))

    def test_objects_of_a_target_are_its_flat_object_directory(self):
        make_build_tree(self.build, extra=[
            "obj/api/crypto/presealed_audio_relay/second_source.obj",
            "obj/api/crypto/presealed_audio_relay/nested/other.obj",          # not flat: another target's directory
            "obj/api/crypto/presealed_audio_relay.lib",
            "obj/api/crypto/presealed_audio_relay/presealed_audio_relay.o",   # not an .obj
        ])
        self.assertEqual(PW.companion_objects(self.build, "api/crypto:presealed_audio_relay"),
                         ["obj/api/crypto/presealed_audio_relay/presealed_audio_relay.obj",
                          "obj/api/crypto/presealed_audio_relay/second_source.obj"])
        self.assertEqual(PW.companion_objects(self.build, "//modules/audio_coding:opus_standalone"),
                         ["obj/modules/audio_coding/opus_standalone/opus_standalone.obj"])

    def test_a_target_that_produced_nothing_stops_the_packaging(self):
        make_build_tree(self.build)
        for label in ("api/crypto:never_built", "nowhere:x"):
            r = self.quiet(PW.companion_objects, self.build, label)
            self.assertEqual(r[0:2], ("exit", 1), label)
            self.assertIn("no object under", r[2])
        os.makedirs(os.path.join(self.build, "obj", "api", "crypto", "empty_target"))
        self.assertEqual(self.quiet(PW.companion_objects, self.build, "api/crypto:empty_target")[0:2], ("exit", 1))

    def test_test_code_is_refused(self):
        for rel in ("obj/api/crypto/relay_unittests/relay_unittest.obj",
                    "obj/api/crypto/relay_fuzz/relay_fuzzer.obj",
                    "obj/api/crypto/relay_t/relay_test.obj",
                    "obj/api/crypto/relay_t/test_helpers.obj",
                    "obj/test/x/x/x.obj"):
            d = os.path.dirname(rel)
            shutil.rmtree(os.path.join(self.build, "obj"), ignore_errors=True)
            touch(os.path.join(self.build, *rel.split("/")), 10)
            label = "/".join(d.split("/")[1:-1]) + ":" + d.split("/")[-1]
            r = self.quiet(PW.companion_objects, self.build, label)
            self.assertEqual(r[0:2], ("exit", 1), rel)
            self.assertIn("test code", r[2], rel)

    def test_member_keys_match_however_the_name_is_stored(self):
        keys = PW.member_keys(["obj\\a\\b\\c.obj", "C:\\w\\src\\out\\obj\\x\\y\\z.obj", "d.obj"])
        for rel in ("obj/a/b/c.obj", "obj/x/y/z.obj", "d.obj"):
            self.assertIn(rel, keys)
        self.assertNotIn("obj/q/q.obj", keys)

    def test_merge_adds_every_companion_object_once(self):
        make_build_tree(self.build)
        fake = FakeLibExe(members=["obj/base/foo/foo.obj"])
        PW.subprocess.run = fake
        lib = os.path.join(self.build, "obj", "webrtc.lib")
        labels = ["api/crypto:frame_crypto_transformer", "api/crypto:presealed_audio_relay",
                  "modules/audio_coding:opus_standalone", "api/crypto:presealed_audio_relay"]
        r = self.quiet(PW.merge_companions, self.build, lib, labels)
        self.assertEqual(r[0], "ok", r[2])
        merged = r[1]
        self.assertTrue(merged.endswith("webrtc-merged.lib"))
        self.assertGreater(os.path.getsize(merged), os.path.getsize(lib))
        lines = fake.rsp[merged]
        self.assertEqual(lines[0], lib)
        got = sorted(os.path.relpath(l, self.build).replace(os.sep, "/") for l in lines[1:])
        self.assertEqual(got, ["obj/api/crypto/frame_crypto_transformer/frame_crypto_transformer.obj",
                               "obj/api/crypto/presealed_audio_relay/presealed_audio_relay.obj",
                               "obj/modules/audio_coding/opus_standalone/opus_standalone.obj"])
        self.assertEqual(len(got), len(set(got)))

    def test_an_object_the_library_already_holds_is_not_merged_again(self):
        make_build_tree(self.build)
        held = "obj/api/crypto/presealed_audio_relay/presealed_audio_relay.obj"
        fake = FakeLibExe(members=[held.replace("/", "\\")])
        PW.subprocess.run = fake
        lib = os.path.join(self.build, "obj", "webrtc.lib")
        r = self.quiet(PW.merge_companions, self.build, lib,
                       ["api/crypto:presealed_audio_relay", "api/crypto:frame_crypto_transformer"])
        self.assertEqual(r[0], "ok", r[2])
        self.assertIn("already in the library", r[2])
        names = [os.path.basename(l) for l in fake.rsp[r[1]][1:]]
        self.assertEqual(names, ["frame_crypto_transformer.obj"])

    def test_nothing_to_merge_returns_the_library_itself(self):
        make_build_tree(self.build)
        held = ["obj/api/crypto/presealed_audio_relay/presealed_audio_relay.obj"]
        PW.subprocess.run = FakeLibExe(members=held)
        lib = os.path.join(self.build, "obj", "webrtc.lib")
        r = self.quiet(PW.merge_companions, self.build, lib, ["api/crypto:presealed_audio_relay"])
        self.assertEqual((r[0], r[1]), ("ok", lib))

    def test_an_unlistable_library_does_not_stop_the_merge(self):
        make_build_tree(self.build)
        fake = FakeLibExe(list_rc=1)
        PW.subprocess.run = fake
        lib = os.path.join(self.build, "obj", "webrtc.lib")
        r = self.quiet(PW.merge_companions, self.build, lib, ["api/crypto:presealed_audio_relay"])
        self.assertEqual(r[0], "ok", r[2])
        self.assertIn("could not list", r[2])
        self.assertEqual(len(fake.rsp[r[1]]), 2)

    def test_a_merge_that_does_not_grow_the_library_fails(self):
        make_build_tree(self.build)
        fake = FakeLibExe()

        def tiny_output(cmd, **kw):
            if "/LIST" in cmd:
                return fake(cmd, **kw)
            touch([a for a in cmd if a.startswith("/OUT:")][0][len("/OUT:"):], 5)     # smaller than webrtc.lib
            return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")
        PW.subprocess.run = tiny_output
        lib = os.path.join(self.build, "obj", "webrtc.lib")
        r = self.quiet(PW.merge_companions, self.build, lib, ["api/crypto:presealed_audio_relay"])
        self.assertEqual(r[0:2], ("exit", 1))
        self.assertIn("not larger", r[2])

    def test_report_names_what_the_library_leaves_out(self):
        make_build_tree(self.build, extra=["obj/base/stray/stray.obj"] +
                        ["obj/base/held/held%d.obj" % i for i in range(1200)])
        members = ["obj/base/held/held%d.obj" % i for i in range(1200)]
        PW.subprocess.run = FakeLibExe(members=members)
        r = self.quiet(PW.report_left_out, self.build, "fake-lib.exe", "x.lib", [])
        self.assertIn("obj/base/stray/stray.obj", r[2])
        self.assertIn("not members of the shipped library", r[2])
        # the libc++ objects ship in their own library and are never reported
        touch(os.path.join(self.build, "obj", "buildtools", "third_party", "libc++", "libc++", "string.obj"), 10)
        r = self.quiet(PW.report_left_out, self.build, "fake-lib.exe", "x.lib", [])
        self.assertNotIn("string.obj", r[2])
        # names without a build path: no report rather than a wrong one
        PW.subprocess.run = FakeLibExe(members=["held%d.obj" % i for i in range(1200)])
        r = self.quiet(PW.report_left_out, self.build, "fake-lib.exe", "x.lib", [])
        self.assertIn("carry no build path", r[2])

    def test_argument_parsing(self):
        p = PW.parse_args(["src", "out", "stage", "rel", "--libcxx", "--companion", "a:b", "--companion", "c/d:e"])
        self.assertEqual(p, (["src", "out", "stage", "rel"], True, ["a:b", "c/d:e"]))
        self.assertEqual(PW.parse_args(["src", "out", "stage", "rel"]), (["src", "out", "stage", "rel"], False, []))
        for bad in (["src", "out", "stage"], ["src", "out", "stage", "rel", "extra.obj"],
                    ["src", "out", "stage", "rel", "--companion"], ["src", "out", "stage", "rel", "--bogus"], []):
            self.assertIsNone(PW.parse_args(bad), bad)

    def test_main_end_to_end_with_a_stand_in_lib_exe(self):
        src = os.path.join(self._tmp.name, "src")
        for d in PW.ROOT_DIRS:
            touch(os.path.join(src, d, "x.h"), 1)
        for i in range(1100):
            touch(os.path.join(src, "api", "h%d.h" % i), 1)
        make_build_tree(self.build)
        fake = FakeLibExe(members=["obj/base/foo/foo.obj"])
        PW.subprocess.run = fake
        stage, out = os.path.join(self._tmp.name, "stage"), os.path.join(self._tmp.name, "release")
        argv = sys.argv
        sys.argv = ["package-windows.py", src, self.build, stage, out,
                    "--companion", "api/crypto:frame_crypto_transformer",
                    "--companion", "api/crypto:presealed_audio_relay",
                    "--companion", "modules/audio_coding:opus_standalone"]
        try:
            r = self.quiet(PW.main)
        finally:
            sys.argv = argv
        self.assertEqual((r[0], r[1]), ("ok", 0), r[2])
        merged = os.path.join(self.build, "obj", "webrtc-merged.lib")
        self.assertEqual(os.path.getsize(os.path.join(stage, "webrtc.lib")), os.path.getsize(merged))
        self.assertEqual(os.path.getsize(os.path.join(out, "webrtc.lib")), os.path.getsize(merged))
        self.assertTrue(os.path.isfile(os.path.join(out, "webrtc-headers.zip")))
        self.assertEqual(len(fake.rsp[merged]), 4)     # webrtc.lib + the three companion objects
        # a missing companion target stops main() before anything is staged
        shutil.rmtree(stage)
        shutil.rmtree(out)
        sys.argv = ["package-windows.py", src, self.build, stage, out, "--companion", "api/crypto:never_built"]
        try:
            r = self.quiet(PW.main)
        finally:
            sys.argv = argv
        self.assertEqual(r[0:2], ("exit", 1))
        self.assertFalse(os.path.exists(stage))


# --------------------------------------------------------------------------
# 4b. the workflow lists, builds and packages the same companion targets, and
#     every library target the series adds is accounted for
# --------------------------------------------------------------------------

# Library targets that the series adds to the engine tree (outside sdk/, which the
# Windows build does not compile) and that are NOT companions, with the reason they are
# already in webrtc.lib. A new entry in a patch that is in neither list fails
# test_every_library_target_of_the_series_is_accounted_for.
IN_WEBRTC_CLOSURE = {
    "rtc_base:qaudion_tuning": "P8: audio, the Opus wrapper and the transport depend on it; the gate G8 has found "
                               "its symbols in webrtc.lib since the first Windows release",
}


def companion_targets():
    text = read_workflow()
    m = re.search(r'^      COMPANION_TARGETS: "([^"]*)"$', text, re.M)
    if not m:
        raise AssertionError("the build job has no COMPANION_TARGETS line")
    return m.group(1).split()


def series_library_targets():
    """(label, patch) for every library target added in a BUILD.gn of the engine tree
    (series lines with dir '.'), outside sdk/ and outside test targets."""
    out = []
    with open(os.path.join(M150, "series"), encoding="utf-8") as f:
        patches = [l.split(None, 1)[1].strip() for l in f if l.strip() and not l.lstrip().startswith("#")
                   and l.split(None, 1)[0] == "."]
    kind = re.compile(r'^\+\s*(rtc_library|rtc_source_set|rtc_static_library|source_set|static_library)\("([^"]+)"\)')
    for p in patches:
        cur = None
        with open(os.path.join(M150, "patches", p), encoding="utf-8", errors="replace") as f:
            for line in f:
                if line.startswith("+++ b/"):
                    cur = line[6:].strip()
                    continue
                m = kind.match(line)
                if m and cur and cur.endswith("BUILD.gn") and not cur.startswith("sdk/"):
                    name = m.group(2)
                    if re.search(r"(unittest|_tests?$|^test_|mock)", name):
                        continue
                    out.append(("%s:%s" % (os.path.dirname(cur), name), p))
    return out


class CompanionWiring(unittest.TestCase):
    def test_the_list_is_the_three_known_targets(self):
        self.assertEqual(sorted(companion_targets()),
                         ["api/crypto:frame_crypto_transformer", "api/crypto:presealed_audio_relay",
                          "modules/audio_coding:opus_standalone"])
        for t in companion_targets():
            PW.parse_companion(t)

    def test_the_build_step_builds_the_list_next_to_webrtc(self):
        run = find_step("build", "Build webrtc.lib (x64, release)")
        self.assertRegex(run, r"autoninja\.bat -C out/win-x64 webrtc \$COMPANION_TARGETS\"")
        self.assertNotIn("opus_standalone", run.replace("COMPANION_TARGETS", ""))   # no second, hand-written list

    def test_the_stage_step_packages_the_same_list(self):
        run = find_step("build", "Stage webrtc.lib")
        self.assertIn('for t in $COMPANION_TARGETS; do args+=(--companion "$t"); done', run)
        self.assertIn('--libcxx "${args[@]}"', run)
        self.assertNotIn(".obj", run, "an object path is hand-written in the step")
        # the gates run after the staging, on what it staged
        names = [n for (j, n, _r) in workflow_steps(read_workflow()) if j == "build"]
        i = [k for k, n in enumerate(names) if n.startswith("Stage webrtc.lib")][0]
        self.assertTrue(names[i + 1].startswith("Gate G1-G14"), names)

    def test_every_library_target_of_the_series_is_accounted_for(self):
        companions = set(companion_targets())
        seen = series_library_targets()
        self.assertTrue(any(l == "api/crypto:presealed_audio_relay" for l, _p in seen), seen)
        self.assertTrue(any(l == "modules/audio_coding:opus_standalone" for l, _p in seen), seen)
        for label, patch in seen:
            self.assertTrue(label in companions or label in IN_WEBRTC_CLOSURE,
                            "%s (added by %s) is neither in COMPANION_TARGETS nor declared in IN_WEBRTC_CLOSURE: "
                            "if nothing under //:webrtc depends on it, its objects are not in webrtc.lib" % (label, patch))
        for label in IN_WEBRTC_CLOSURE:
            self.assertIn(label, [l for l, _p in seen], "%s is declared but no patch adds it any more" % label)

    def test_the_test_workflow_watches_the_script(self):
        with open(os.path.join(HERE, "..", "..", ".github", "workflows", "test-windows-ci.yml"), encoding="utf-8") as f:
            text = f.read()
        self.assertEqual(text.count("'m150/ci/package-windows.py'"), 2)      # pull_request and push


if __name__ == "__main__":
    unittest.main(verbosity=2)
