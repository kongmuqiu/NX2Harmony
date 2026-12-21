"""Cross-backend lifecycle checks. Node 22.18+ also runs the actual ArkTS methods."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1] / "backends"


def inset_code(page):
    begin = page.index("  private insetsEpoch:")
    end = page.index("\n  };", page.index("  private insetsChanged:", begin)) + 5
    methods = page.index("  private unwatchInsets():")
    last = page.index("\n  }", page.index("  private refreshInsets(", methods)) + 4
    return page[begin:end] + "\n" + page[methods:last]


class ControlInsets(unittest.TestCase):
    def test_lifecycle(self):
        policies = set()
        for backend in ("LZA", "MKW", "OOT", "SW5", "KSA", "NativeGames-harmonyos"):
            page = (ROOT / backend / "entry/src/main/ets/pages/Game.ets").read_text("utf8")
            policies.add(inset_code(page))
            for event in ("onPageHide", "aboutToDisappear", "onPageShow"):
                start = page.index("  " + event + "():")
                method = page[start:page.index("\n  }", start)]
                if event == "onPageShow":
                    self.assertLess(method.index("this.controlsForeground = true;"),
                                    method.index("this.refreshInsets();"))
                else:
                    self.assertIn("this.cancelInsets();", method)
                    self.assertIn("this.unwatchInsets();", method)
        self.assertEqual(len(policies), 1)

    @unittest.skipUnless(shutil.which("node"), "optional Node runtime not installed")
    def test_navigation_transition(self):
        node = shutil.which("node")
        version = subprocess.check_output([node, "--version"], text=True, timeout=10)
        if tuple(map(int, version.strip().lstrip("v").split(".")[:2])) < (22, 18):
            self.skipTest("optional runtime check needs Node 22.18 or newer")
        page = (ROOT / "SW5/entry/src/main/ets/pages/Game.ets").read_text("utf8")
        with tempfile.TemporaryDirectory() as temp:
            test = Path(temp) / "insets.mts"
            test.write_text(HARNESS.replace("// POLICY", inset_code(page)), encoding="utf8")
            result = subprocess.run([node, str(test)], text=True, capture_output=True, timeout=15)
            self.assertEqual(result.returncode, 0, result.stderr)


HARNESS = r"""
import assert from 'node:assert/strict';
const timers = new Map();
let next = 0;
function setTimeout(cb, delay) { assert.ok(delay > 0); timers.set(++next, cb); return next; }
function clearTimeout(id) { timers.delete(id); }
async function flush() { await Promise.resolve(); await Promise.resolve(); }
async function settle() {
  assert.equal(timers.size, 1);
  const [id, cb] = timers.entries().next().value;
  timers.delete(id); cb(); await flush();
  assert.equal(timers.size, 0);
}
const listeners = new Set();
let nav = 0, cut = 84, events = true;
const main = {
  on(key, cb) {
    if (!events) throw Error('unsupported');
    assert.equal(key, 'avoidAreaChange');
    assert.ok(!listeners.has(cb)); listeners.add(cb);
  },
  off(key, cb) { assert.equal(key, 'avoidAreaChange'); assert.ok(listeners.delete(cb)); },
  getWindowAvoidArea(type) {
    return type === 2 ? { leftRect:{ width:cut }, rightRect:{ width:0 } } :
      { bottomRect:{ height:nav } };
  }
};
const window = {
  AvoidAreaType: { TYPE_CUTOUT:2, TYPE_NAVIGATION_INDICATOR:4 },
  getLastWindow: () => Promise.resolve(main)
};
class Page {
  pageAlive = true; controlsForeground = true;
  areaWidth = 800; areaHeight = 400;
  insetLeft = 0; insetRight = 0; insetBottom = 0; resetVersion = 0;
  context() {}
  getUIContext() { return { px2vp: v => v / 2 }; }
  hide() { this.cancelInsets(); this.unwatchInsets(); this.controlsForeground = false; }
  // POLICY
}
const p = new Page();
p.refreshInsets(); await flush(); await settle();
assert.equal(p.insetLeft, 42); assert.equal(p.resetVersion, 1);
p.hide(); assert.equal(listeners.size, 0);
nav = 94; p.controlsForeground = true;
p.refreshInsets(); await flush(); assert.equal(p.insetBottom, 0);
nav = 0; await settle(); assert.equal(p.resetVersion, 1); // lost event
const [cb] = listeners;
cb({ type: 3 }); assert.equal(timers.size, 0);
nav = 94; cb({ type: 4 }); await flush();
nav = 0; cb({ type: 4 }); await flush();
await settle(); assert.equal(p.resetVersion, 1); // burst
cut = 200; nav = 100; cb({ type: 2 }); await flush();
assert.equal(p.insetLeft, 100); await settle();
assert.equal(p.insetBottom, 48); // real change, clamped
assert.equal(listeners.size, 1);
nav = 0; cb({ type: 4 }); p.hide(); await flush();
assert.equal(timers.size, 0); assert.equal(listeners.size, 0);
assert.equal(p.insetBottom, 48);
cb({ type: 2 }); p.refreshInsets(); assert.equal(timers.size, 0);
events = false; p.controlsForeground = true;
p.refreshInsets(); await flush(); await settle();
assert.equal(p.insetBottom, 0);
p.refreshInsets(); p.pageAlive = false; p.cancelInsets(); p.unwatchInsets();
await flush(); assert.equal(listeners.size, 0); assert.equal(timers.size, 0);
"""
