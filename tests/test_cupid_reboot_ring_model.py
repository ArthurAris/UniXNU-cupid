"""Tests for the cupid reboot(2) attribution diagnostic.

The state-machine scenarios run tools/cupid_reboot_ring_model.c, which repeats
the kernel ring/CAS/latch logic.  The patch checks only guard the hooks that
cannot be executed on the host; the compile gate is separate.
"""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / "patches/xnu/cupid-userfault-pager-diag.patch"
MODEL_SRC = ROOT / "tools/cupid_reboot_ring_model.c"

# The diagnostic branch's baseline: its patch predates the reboot(2) ring.
BASELINE = "906258880d404cfdde711c64b9b49d34f15d13f6"


def parse_kv(text):
    values = {}
    for token in text.split():
        if "=" in token:
            key, value = token.split("=", 1)
            values[key] = value
    return values


def parse_output(output):
    lines = output.strip().splitlines()
    assert lines[0].startswith("design="), lines
    report = lines[1]
    assert lines[-1] == "end", lines
    if report.startswith("last "):
        return {"kind": "last", "last": parse_kv(report), "rejs": []}
    parts = report.split(" rej ")
    win = parse_kv(parts[0])
    kind = "win"
    if win.get("win") in ("unknown", "other"):
        kind = win["win"]
    return {"kind": kind, "win": win, "rejs": [parse_kv("rej " + p) for p in parts[1:]]}


def patch_section(patch, path):
    marker = f"diff --git a/{path} b/{path}"
    assert marker in patch, f"patch has no {path} section"
    start = patch.index(marker)
    end = patch.find("\ndiff --git ", start + 1)
    return patch[start:] if end < 0 else patch[start:end]


def assert_hooks(patch):
    shutdown = patch_section(patch, "bsd/kern/kern_shutdown.c")
    assert shutdown.count("cupid_rb_mark(CUPID_RB_WIN);") == 1
    cas = shutdown.index("OSCompareAndSwap(0, 1, &system_inshutdown)")
    win = shutdown.index("cupid_rb_mark(CUPID_RB_WIN);")
    lock = shutdown.index("lck_mtx_lock(&vm_swap_data_lock);")
    assert cas < win < lock, "WIN mark must follow the CAS success, before vm_swap_data_lock"
    assert shutdown.index("cupid_rb_mark(CUPID_RB_QUICK);") < shutdown.index("goto force_reboot;")
    assert shutdown.index("cupid_rb_mark(CUPID_RB_BUSY);") < shutdown.index("return EBUSY;")
    assert shutdown.index("self = (struct proc *)current_proc();") < \
        shutdown.index("cupid_rb_shutdown_enter();") < shutdown.index("p = proc_find(1);")
    assert shutdown.index("cupid_rb_init_sigterm();") < shutdown.index("psignal(p, SIGTERM);")
    assert "uint64_t caller2;" in shutdown
    assert "uint8_t  sg;" in shutdown
    assert "cupid_rb_report(void)" in shutdown

    # cupid_rb_read must bracket the copy with two seq loads; one load alone
    # can return a slot that a later request reused mid-copy.
    read = shutdown[shutdown.index("cupid_rb_read(struct cupid_rb_rec *src"):
                    shutdown.index("cupid_rb_write(")]
    assert read.count("os_atomic_load(&src->seq, acquire)") == 2, \
        "cupid_rb_read needs a seq load before and after the copy"
    assert "os_atomic_thread_fence(seq_cst);" in read
    assert read.index("dst->comm[sizeof(dst->comm) - 1] = '\\0';") > \
        read.rindex("os_atomic_load(&src->seq, acquire)")

    kern_xxx = patch_section(patch, "bsd/kern/kern_xxx.c")
    assert kern_xxx.count("reboot_kernel(uap->opt") == 1
    assert kern_xxx.index("cupid_rb_note(") < kern_xxx.index("error = reboot_kernel(uap->opt, message);")

    vfs = patch_section(patch, "bsd/vfs/vfs_subr.c")
    assert "cupid2=%s" in vfs
    assert "cupid_rb_report()" in vfs


class ModelTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="cupid-rb-tests-")
        model = os.environ.get("MODEL")
        if model:
            cls.model = model
        else:
            cls.model = str(Path(cls.tmp.name) / "model")
            cc = os.environ.get("CC", "cc")
            subprocess.run(
                [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                 str(MODEL_SRC), "-o", cls.model],
                check=True,
            )

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_model(self, design, scenario):
        result = subprocess.run(
            [self.model, f"--design={design}", f"--scenario={scenario}"],
            check=True, text=True, capture_output=True,
        )
        return parse_output(result.stdout)

    def test_ring_names_cas_winner_and_loser(self):
        parsed = self.run_model("ring", "win_then_busy")
        self.assertEqual(parsed["kind"], "win")
        self.assertEqual(parsed["win"]["s"], "1")
        self.assertEqual(parsed["win"]["w"], "1")
        self.assertEqual(parsed["win"]["g"], "-")
        self.assertEqual(len(parsed["rejs"]), 1)
        self.assertEqual(parsed["rejs"][0]["s"], "2")
        self.assertEqual(parsed["rejs"][0]["t"], "b")
        self.assertEqual(parsed["rejs"][0]["g"], "1")

    def test_last_writer_cannot_name_winner(self):
        old = self.run_model("last-writer", "win_then_busy")
        new = self.run_model("ring", "win_then_busy")
        self.assertEqual(old["kind"], "last")
        self.assertEqual(old["last"]["s"], "2")
        self.assertNotIn("win", old)
        self.assertNotEqual(old["last"]["s"], "1")
        self.assertEqual(new["kind"], "win")
        self.assertEqual(new["win"]["s"], "1")

    def test_two_threads_pairs_by_thread(self):
        parsed = self.run_model("ring", "two_threads")
        self.assertEqual(parsed["win"]["s"], "1")
        self.assertEqual(parsed["win"]["p"], "42")
        self.assertEqual(parsed["win"]["w"], "1")
        self.assertEqual(parsed["rejs"][0]["s"], "2")

    def test_quick_loser_is_quick(self):
        parsed = self.run_model("ring", "quick_loser")
        self.assertEqual(parsed["rejs"][0]["t"], "q")

    def test_five_requests_keep_winner_snapshot(self):
        parsed = self.run_model("ring", "five_requests")
        self.assertEqual(parsed["win"]["s"], "1")
        self.assertEqual([r["s"] for r in parsed["rejs"]], ["5", "4", "3"])

    def test_winner_evicted_snapshot_survives(self):
        parsed = self.run_model("ring", "winner_evicted")
        self.assertEqual(parsed["win"]["s"], "1")
        self.assertEqual([r["s"] for r in parsed["rejs"]], ["6", "5", "4"])

    def test_no_init_sigterm_is_N(self):
        parsed = self.run_model("ring", "no_init_sigterm")
        self.assertEqual(parsed["win"]["g"], "-")
        self.assertEqual(parsed["rejs"][0]["g"], "N")

    def test_unset_latch_is_dash(self):
        parsed = self.run_model("ring", "unset_latch")
        self.assertEqual(parsed["rejs"][0]["g"], "-")

    def test_cleared_slot_is_skipped(self):
        parsed = self.run_model("ring", "cleared_slot")
        self.assertEqual(parsed["win"]["s"], "1")
        self.assertEqual(parsed["rejs"], [])

    def test_slot_reused_mid_read_is_skipped(self):
        parsed = self.run_model("ring", "reused_mid_read")
        self.assertEqual(parsed["win"]["s"], "1")
        self.assertEqual(parsed["rejs"], [])

    def test_single_read_leaks_reused_slot(self):
        stale = self.run_model("ring-single-read", "reused_mid_read")
        self.assertEqual(stale["win"]["s"], "1")
        self.assertEqual([r["s"] for r in stale["rejs"]], ["2"])

    def test_non_winner_panic_marks_other(self):
        parsed = self.run_model("ring", "non_winner_panic")
        self.assertEqual(parsed["kind"], "other")
        self.assertEqual(parsed["win"]["s"], "1")
        self.assertEqual(parsed["win"]["w"], "0")
        self.assertEqual(parsed["rejs"][0]["s"], "2")

    def test_budget_fits_panic_text(self):
        result = subprocess.run(
            [self.model, "--design=ring", "--scenario=budget"],
            check=True, text=True, capture_output=True,
        )
        report = result.stdout.strip().splitlines()[1]
        self.assertLessEqual(len(report), 512)
        self.assertTrue(report.startswith("win "))
        self.assertLess(report.index("win "), report.index(" rej "))
        self.assertEqual(report.count(" rej "), 3)
        base = (
            "vnode_rele_ext: vp 0xffffffffffffffff usecount -ve : -2147483648.  "
            "v_tag = -2147483648, v_type = -2147483648, v_flag = ffffffff. "
            "iocount = -2147483648, holdcount = 4294967295, lflag = ffffffff, "
            "writecount = -2147483648. cupid rb=0xffffffffffffffff/"
            "18446744073709551615/ccccccccccccccccccc cupid2="
        )
        self.assertLess(len(base) + len(report), 1000)


class PatchTests(unittest.TestCase):
    def test_working_tree_patch_has_hooks(self):
        assert_hooks(PATCH.read_text())

    def test_baseline_patch_is_rejected(self):
        old = subprocess.check_output(
            ["git", "-C", str(ROOT), "show",
             f"{BASELINE}:patches/xnu/cupid-userfault-pager-diag.patch"],
            text=True,
        )
        with self.assertRaises(AssertionError):
            assert_hooks(old)

    def test_patch_has_all_pager_hunks(self):
        patch = PATCH.read_text()
        for path in (
            "osfmk/arm64/sleh.c",
            "osfmk/vm/vm_fault.c",
            "osfmk/vm/vm_dyld_pager.c",
            "osfmk/vm/vm_shared_region_pager.c",
            "bsd/kern/kern_shutdown.c",
            "bsd/kern/kern_xxx.c",
            "bsd/vfs/vfs_subr.c",
        ):
            patch_section(patch, path)

    def test_report_format_is_capped(self):
        patch = PATCH.read_text()
        shutdown = patch_section(patch, "bsd/kern/kern_shutdown.c")
        self.assertIn("static char buf[512];", shutdown)
        self.assertIn("i < 3", shutdown)
        self.assertIn("win=unknown orphan=%u", shutdown)


if __name__ == "__main__":
    unittest.main()
