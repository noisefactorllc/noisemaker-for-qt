#!/usr/bin/env python3
"""App-free regression tests for the shell parity gate contract (task T6).

Adapted from the Godot sibling's test_harness_contract.py: same behavioral
contract (a sweep must exit nonzero on any FAIL, a forged shell [PASS] line
backed by a nonzero exit or an incomplete report must still be graded FAIL,
CHAOS/DEFER are distinct from FAIL, the batch render happens in ONE process
launch, run.sh/run_samples.sh reject a stale candidate when the renderer
fails), with the fake CANDIDATE renderer throughout being **nm-render**, not
Godot:

  - Every env override that used to be `GODOT=<fake>` is `NM_RENDER=<fake>`
    here -- this repo's run.sh/run_samples.sh/sweep.sh all read NM_RENDER,
    never GODOT; keeping the old variable name would make these tests
    silently exercise the REAL nm-render binary instead of the fake one.
  - The fake batch-manifest renderer parses nm-render's own manifest shape
    (a flat JSON ARRAY of {graph,out,size,time,frames}), not Godot's
    {"entries": [...]} object.
  - Tests that drive sweep.sh normally set SKIP_GOLDEN=1: this repo's sweep.sh
    has a golden-MINTING phase godot's does not (task-T6-brief.md). The mint
    failure test runs that phase with a fake node; no unit test launches a
    real browser or needs NM_REFERENCE_ROOT.

Plus tests with no Godot-sibling equivalent, for behavior this repo adds
beyond a literal port:
  - test_sweep_records_defer_as_distinct_from_policy_skip (DEFER verdict,
    task-T6-brief.md's stage-classification)
  - test_batch_manifest_includes_only_names_with_graph_and_clears_stale_candidate
    (make-batch-manifest.py's own contract differs from godot's: no
    run_seconds/sample_every fields, gated on graph.json not golden.png)
  - test_ledger_rejects_incomplete_universe (write-ledger.py's new
    parity/programs/*.dsl completeness gate)
  - test_single_golden_mint_captures_the_loaded_program_after_a_slow_compile
    and test_batch_golden_mint_captures_each_loaded_program_after_a_slow_compile
    (the golden minters wait for the loaded DSL, not the demo's previous
    program)
  - test_single_golden_mint_waits_for_the_host_overlay_regeneration,
    test_single_golden_mint_exports_the_host_texture_it_sampled,
    test_batch_golden_mint_settles_host_inputs_and_drops_stale_textures and
    test_runner_passes_saved_host_textures_to_the_renderer (asyncInit
    overlays settle before capture and the reference's host textures reach
    the candidate)
  - test_timed_golden_mint_starts_from_cleared_graph_state (a timed series
    starts from zeroed graph state) and
    test_live_dsl_sweep_passes_saved_host_textures_to_the_renderer (GAP-035)
  - test_golden_mints_export_the_asyncinit_overlay_they_sampled,
    test_runner_passes_reference_overlays_only_when_asked,
    test_batch_manifest_passes_reference_overlays_only_when_asked and
    test_live_dsl_sweep_passes_reference_overlays_only_when_asked (the
    reference's asyncInit overlays reach the candidate only under
    NM_REFERENCE_OVERLAYS=1)
  - test_batch_golden_mint_rebuilds_controls_for_a_same_structure_fixture
    and test_golden_mints_fail_without_the_demo_program_state (a batch mint
    equals the single mint of a fixture whose effect structure matches the
    previous fixture's; GAP-041)
  - test_scripts_test_rejects_a_reference_checkout_that_is_not_at_the_pin and
    test_fixture_coverage_rejects_a_reference_checkout_that_is_not_at_the_commit
    (a reference checkout whose HEAD is not the pin stops the run; GAP-054)
  - test_summary_installs_the_lockfile_playwright_and_its_own_chromium
    (the bootstrap installs the lockfile Playwright and the Chromium build
    that the loaded package names; GAP-053)
  - test_summary_selects_the_apple_gpu_route_on_macos and
    test_sweep_prints_the_renderer_error_when_nm_render_fails_to_start
    (the macOS defaults and the renderer failure output; GAP-059)
  - test_sweep_applies_the_apple_m2_policies_only_on_an_apple_m2 (the
    Apple M2 NEAR policies leave other hosts' bars unchanged; GAP-058)
"""

import os
import json
import shutil
import stat
import subprocess
import tempfile
import unittest
import zlib
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]

# Stand-in reference for the golden minters (no browser). compileGraph gives
# every program one pass; the fake demo gives it one pass too, so batch
# minting's pass-count check agrees. A program naming "mesh0" reads a mesh
# texture; one naming "text" samples the host texture textTex_step_1; one
# naming "sim" declares the state texture global_sim_state.
FAKE_REFERENCE_COMPILER = """
export function compileGraph (source) {
  const inputs = {}
  if (source.includes('mesh0')) inputs.meshPositions = 'global_mesh0_positions_chain_0'
  if (/ text /.test(source)) inputs.textTex = 'textTex_step_1'
  if (/ overlay /.test(source)) inputs.overlayTex = 'node_1_overlayTex'
  const textures = / sim/.test(source) ? { global_sim_state: { width: 1, height: 1 } } : {}
  return { id: 'exported', source, passes: [{ id: 'p0', program: 'fill', inputs }], programs: {}, textures, renderSurface: 'o0' }
}
"""

# Stand-in shade-mcp BrowserSession. Its page follows Playwright's argument
# order (evaluate(fn, arg), waitForFunction(fn, arg, options)) and simulates
# the demo, counting page calls as ticks:
# - A run click swaps the presented graph COMPILE_TICKS later, like a slow
#   effect load and compile. Until then the previous program stays presented.
# - render() fills o0 with the color the presented source names
#   ("fill R G B"), or, for a program that names mesh0, the color its loaded
#   mesh text names (black if empty); replaced by its overlay once traced and
#   by the host text texture once uploaded.
# - "overlay R G B" is an asyncInit overlay of node_1, uploaded as the
#   backend texture node_1_overlayTex that the pass samples. The load traces
#   it with the pipeline's global parameters (gray) and schedules the host's
#   regeneration with the step's own parameters (R G B) DEBOUNCE_TICKS later.
#   Each trace takes TRACE_TICKS; a newer trace cancels an older one.
#   resize() cancels the traces and the pending regeneration and traces gray
#   again, like the reference pipeline.resize() -> initAsyncEffects().
# - "text R G B" makes the host upload textTex_step_1 (R G B) TEXT_TICKS
#   after the swap, at the renderer's size.
# - "sim" is a stateful solver: each render() adds 1 to its state texture
#   and fills o0 with (state, 0, 0). Like the paused demo's
#   renderSingleFrameIfPaused, the load renders the new graph PAUSED_RENDERS
#   times before the harness takes over.
# - "fn R G B" is a function-valued parameter. Like the demo's
#   checkStructureAndApplyState, a load whose effect structure (the source's
#   words without numbers) equals window.__noisemakerProgramState._structure
#   reuses the controls, and fn then binds as 0 (black); a load that
#   rebuilds the controls binds its default, R G B. The page boots with the
#   structure of its default program, "fill". FAKE_HARNESS_NO_PROGRAM_STATE=1
#   removes window.__noisemakerProgramState.
FAKE_SHADE_HARNESS = """
const COMPILE_TICKS = 25
const PAUSED_RENDERS = 22
const DEBOUNCE_TICKS = 8
const TRACE_TICKS = 12
const TEXT_TICKS = 10
const GLOBAL_OVERLAY = [128, 128, 128, 255]

function colorAfter (word, source) {
  const m = new RegExp(word + ' (\\\\d+) (\\\\d+) (\\\\d+)').exec(source)
  return m ? [Number(m[1]), Number(m[2]), Number(m[3]), 255] : null
}

class FakeCanvasElement {
  get width () { return this._width }
  set width (value) { this._width = value }
  get height () { return this._height }
  set height (value) { this._height = value }
}

function makePage (launchArgs = []) {
  let tick = 0
  let pending = null
  let meshText = ''
  const structureOf = (source) => source.split(/\\s+/).filter((word) => word && !/^\\d+$/.test(word))
  const programState = { _structure: ['fill'], removeAllListeners () {} }
  const timers = []
  const at = (delay, fn) => timers.push({ due: tick + delay, fn })
  const texture = (w, h) => ({ handle: {}, width: w, height: h, glFormat: { type: 'UNSIGNED_BYTE' }, data: new Uint8Array(w * h * 4) })
  const o0 = texture(64, 64)
  const simState = texture(1, 1)
  const textures = new Map([['global_o0_read', o0], ['global_sim_state_read', simState]])
  let attached = null
  const gl = {
    FRAMEBUFFER: 1, COLOR_ATTACHMENT0: 2, TEXTURE_2D: 3, FRAMEBUFFER_COMPLETE: 4, RGBA: 5,
    COLOR_BUFFER_BIT: 6, FLOAT: 'FLOAT', HALF_FLOAT: 'HALF_FLOAT', UNSIGNED_BYTE: 'UNSIGNED_BYTE',
    createFramebuffer: () => ({}),
    deleteFramebuffer () {},
    bindFramebuffer () {},
    framebufferTexture2D (target, attachment, textarget, handle) {
      attached = [...textures.values()].find((t) => t.handle === handle)
    },
    checkFramebufferStatus: () => 4,
    getExtension: (name) => name === 'WEBGL_debug_renderer_info' ? { UNMASKED_RENDERER_WEBGL: 'renderer' } : null,
    getParameter: (name) => name === 'renderer' ? `fake renderer ${launchArgs.join(' ')}` : null,
    finish () {},
    clearColor () {},
    clear () { attached.data.fill(0) },
    readPixels (x, y, w, h, format, type, buf) { buf.set(attached.data) }
  }
  const overlayEffect = {
    asyncInit ({ params, draw, isCancelled }) {
      return new Promise((resolve) => at(TRACE_TICKS, () => {
        if (!isCancelled()) draw(params.color)
        resolve()
      }))
    }
  }
  class FakePipeline {
    constructor () {
      this.graph = { id: 'default', source: 'fill 255 0 0', passes: [{}, {}, {}], renderSurface: 'o0' }
      this.isCompiling = false
      this.surfaces = new Map([
        ['o0', { read: 'global_o0_read', write: 'global_o0_read' }],
        ['sim_state', { read: 'global_sim_state_read', write: 'global_sim_state_read' }]
      ])
      this.backend = { gl, textures }
      this.overlay = null
      this.generation = 0
      this._asyncDebounceTimers = new Map()
    }

    _startAsyncInit (nodeId, effectDef, options = {}) {
      if (options.debounce) {
        const timer = { cancelled: false }
        this._asyncDebounceTimers.set(nodeId, timer)
        at(DEBOUNCE_TICKS, () => {
          if (timer.cancelled) return
          this._asyncDebounceTimers.delete(nodeId)
          this._startAsyncInit(nodeId, effectDef, { params: options.params })
        })
        return
      }
      const generation = ++this.generation
      this.overlay = null
      const overlayTexture = texture(8, 8)
      textures.set(`${nodeId}_overlayTex`, overlayTexture)
      effectDef.asyncInit({
        params: options.params,
        draw: (color) => {
          this.overlay = color
          for (let i = 0; i < overlayTexture.data.length; i += 4) overlayTexture.data.set(color, i)
        },
        isCancelled: () => generation !== this.generation
      })
    }

    initAsyncEffects () {
      for (const timer of this._asyncDebounceTimers.values()) timer.cancelled = true
      this._asyncDebounceTimers.clear()
      if (colorAfter('overlay', this.graph.source)) {
        this._startAsyncInit('node_1', overlayEffect, { params: { color: GLOBAL_OVERLAY } })
      }
    }

    load (source) {
      const structure = structureOf(source)
      const previous = programState._structure
      this.controlsRebuilt = !(previous && previous.length === structure.length &&
        previous.every((word, i) => word === structure[i]))
      programState._structure = structure
      const inputs = colorAfter('overlay', source) ? { overlayTex: 'node_1_overlayTex' } : {}
      this.graph = { id: `loaded${tick}`, source, passes: [{ inputs, outputs: { fragColor: 'node_1_out' } }], renderSurface: 'o0' }
      textures.delete('textTex_step_1')
      textures.delete('node_1_overlayTex')
      this.initAsyncEffects()
      const overlay = colorAfter('overlay', source)
      if (overlay) this._startAsyncInit('node_1', overlayEffect, { debounce: true, params: { color: overlay } })
      const text = colorAfter('text', source)
      if (text) {
        at(TEXT_TICKS, () => {
          const t = texture(renderer.width, renderer.width)
          for (let i = 0; i < t.data.length; i += 4) t.data.set(text, i)
          textures.set('textTex_step_1', t)
        })
      }
      for (let i = 0; i < PAUSED_RENDERS; i++) this.render()
    }

    resize (w, h) {
      o0.width = w
      o0.height = h
      o0.data = new Uint8Array(w * h * 4)
      this.initAsyncEffects()
    }

    render () {
      const text = textures.get('textTex_step_1')
      const source = this.graph.source.includes('mesh0') ? meshText : this.graph.source
      const fn = colorAfter('fn', source)
      let color = text ? Array.from(text.data.subarray(0, 4))
        : (this.overlay || (fn && (this.controlsRebuilt ? fn : [0, 0, 0, 255])) ||
           colorAfter('fill', source) || [0, 0, 0, 255])
      if (/ sim/.test(this.graph.source)) {
        simState.data[0] += 1
        color = [simState.data[0], 0, 0, 255]
      }
      for (let i = 0; i < o0.data.length; i += 4) o0.data.set(color, i)
    }
  }
  const pipeline = new FakePipeline()
  const status = { textContent: 'pipeline loaded successfully' }
  const editor = { value: '', dispatchEvent () {} }
  const runButton = {
    click () { pending = { source: editor.value.trim(), at: tick + COMPILE_TICKS } }
  }
  const renderer = {
    width: 64,
    canvas: Object.assign(new FakeCanvasElement(), { style: {} }),
    resize (w, h) {
      this.width = w
      pipeline.resize(w, h)
    },
    async loadOBJFromString (text) { meshText = text; return { success: true, vertexCount: 0 } }
  }
  const elements = { 'dsl-editor': editor, 'dsl-run-btn': runButton, status }
  const pageWindow = {
    __noisemakerRenderingPipeline: pipeline,
    __noisemakerCanvasRenderer: renderer,
    __noisemakerProgramState: process.env.FAKE_HARNESS_NO_PROGRAM_STATE === '1' ? undefined : programState,
    __noisemakerSetPaused () {},
    __noisemakerSetPausedTime () {}
  }
  const step = () => {
    tick++
    if (pending && tick >= pending.at) {
      pipeline.load(pending.source)
      pending = null
      status.textContent = 'compiled successfully'
    }
    for (const timer of timers.filter((t) => t.due <= tick)) {
      timers.splice(timers.indexOf(timer), 1)
      timer.fn()
    }
    globalThis.window = pageWindow
    globalThis.document = { getElementById: (id) => elements[id] ?? null, querySelectorAll: () => [] }
    globalThis.HTMLCanvasElement = FakeCanvasElement
  }
  return {
    async setViewportSize () {},
    async evaluate (fn, arg) {
      step()
      return fn(arg)
    },
    async waitForFunction (fn, arg, options) {
      for (let poll = 0; poll < 10000; poll++) {
        step()
        const value = await fn(arg)
        if (value) return value
      }
      throw new Error('fake waitForFunction timed out')
    }
  }
}

// Like the real harness, launch Chromium through the reference's Playwright
// when it is installed (a test writes a stub), unless the test makes the
// harness bypass it.
async function launchArgs () {
  if (process.env.FAKE_HARNESS_BYPASS_PLAYWRIGHT === '1') return []
  let playwright
  try {
    playwright = await import(new URL('../../../node_modules/playwright/index.mjs', import.meta.url))
  } catch {
    return []
  }
  const browser = await playwright.chromium.launch({ headless: true, args: ['--harness-arg'] })
  return browser.args
}

export class BrowserSession {
  async setup () {
    if (process.env.FAKE_HARNESS_SETUP_FAILS === '1') throw new Error('fake session setup failure')
    this.page = makePage(await launchArgs())
  }
  async setBackend () {}
  get globals () { return { renderingPipeline: '__noisemakerRenderingPipeline' } }
  getConsoleMessages () { return [] }
  clearConsoleMessages () {}
  async teardown () {}
}
"""


def png_pixel(path, x, y):
    """Returns (r, g, b, a) at (x, y) of an 8-bit RGBA PNG whose rows all use filter 0."""
    data = Path(path).read_bytes()
    offset = 8
    width = None
    idat = b""
    while offset < len(data):
        length = int.from_bytes(data[offset:offset + 4], "big")
        kind = data[offset + 4:offset + 8]
        body = data[offset + 8:offset + 8 + length]
        if kind == b"IHDR":
            width = int.from_bytes(body[0:4], "big")
        elif kind == b"IDAT":
            idat += body
        offset += 12 + length
    raw = zlib.decompress(idat)
    stride = 1 + width * 4
    assert raw[y * stride] == 0, "unexpected PNG row filter"
    start = y * stride + 1 + x * 4
    return tuple(raw[start:start + 4])


class FixturePath(type(Path())):
    def write_text(self, data, encoding="utf-8", errors=None):
        with self.open("w", encoding=encoding, errors=errors, newline="\n") as stream:
            return stream.write(data)


def shell_path(path):
    if os.name != "nt":
        return str(path)
    return subprocess.run(["cygpath", "-u", str(path)], check=True,
                          capture_output=True, text=True).stdout.strip()


def shell_bash():
    if os.name != "nt":
        return shutil.which("bash")
    return subprocess.run(["cygpath", "-w", "/usr/bin/bash.exe"], check=True,
                          capture_output=True, text=True).stdout.strip()


def remove_fixture_tree(path):
    def remove_readonly(function, name, error):
        os.chmod(name, stat.S_IWRITE | stat.S_IREAD)
        function(name)
    shutil.rmtree(path, onerror=remove_readonly)


def shell_true():
    return "/bin/true" if os.name == "nt" else shutil.which("true")


class HarnessContractTests(unittest.TestCase):
    def setUp(self):
        self.tmp = FixturePath(tempfile.mkdtemp(prefix="nm-qt-harness-"))

    def tearDown(self):
        remove_fixture_tree(self.tmp)

    def test_summary_accepts_documented_near_but_rejects_fail_and_skip(self):
        root = self.tmp
        parity = root / "parity"
        (root / "scripts").mkdir()
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        (parity / ".venv" / "bin").mkdir(parents=True)
        reference = root / "reference"
        (reference / "node_modules" / "playwright").mkdir(parents=True)
        (reference / "node_modules" / "playwright" / "package.json").write_text("{}")
        (parity / ".venv" / "bin" / "python").write_text("#!/bin/sh\n")
        (parity / ".venv" / "bin" / "python").chmod(0o755)
        shutil.copy2(REPO / "scripts" / "parity-summary", root / "scripts" / "parity-summary")
        (parity / "programs" / "case.dsl").write_text("noise().write(o0)\n")
        (parity / "out" / "case.golden.png").write_bytes(b"golden")
        (parity / "out" / "case.candidate.png").write_bytes(b"candidate")
        (parity / "sweep.sh").write_text(
            "#!/bin/sh\ncp \"$(dirname \"$0\")/fake-ledger.json\" \"$LEDGER_PATH\"\n"
        )
        # The Linux route on every host (the macOS route is tested separately).
        (root / "bin").mkdir()
        (root / "bin" / "uname").write_text("#!/bin/sh\necho Linux\n")
        (root / "bin" / "uname").chmod(0o755)

        def run_summary(verdict, max_diff):
            row = {
                "program": "case", "effect": "synth/noise", "mode": "default",
                "golden": "parity/out/case.golden.png",
                "candidate": "parity/out/case.candidate.png",
                "verdict": verdict, "max_abs_diff": max_diff,
                "mean_abs_diff": 0.001, "ssim": 0.999,
                "passed": verdict == "NEAR", "skipped": verdict == "CHAOS",
                "policy": {"tolerance": 10.001, "ssim_min": 0.99,
                           "strict_tolerance": 2.001, "strict_ssim_min": 0.98,
                           "reason": "documented cross-backend rounding"},
            }
            (parity / "fake-ledger.json").write_text(json.dumps([row]))
            return subprocess.run(
                [shell_bash(), shell_path(root / "scripts" / "parity-summary"), "case"],
                env={**os.environ, "NM_RENDER": shell_true(),
                     "NM_REFERENCE_ROOT": str(reference), "DISPLAY": ":99",
                     "PATH": f"{root / 'bin'}{os.pathsep}{os.environ['PATH']}"},
                capture_output=True, text=True,
            )

        near = run_summary("NEAR", 9.0)
        self.assertEqual(near.returncode, 0, near.stdout + near.stderr)
        self.assertIn('"near":1', near.stdout)
        failed = run_summary("NEAR", 11.0)
        self.assertNotEqual(failed.returncode, 0, failed.stdout + failed.stderr)
        self.assertIn('"fail":1', failed.stdout)
        skipped = run_summary("CHAOS", 9.0)
        self.assertNotEqual(skipped.returncode, 0, skipped.stdout + skipped.stderr)
        self.assertIn('"skip":1', skipped.stdout)

    def _reference_with_two_commits(self, path):
        """A git checkout with shaders/src at two commits; returns (first, second), HEAD at second."""
        git = ["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid",
               "-c", "commit.gpgsign=false", "-C", str(path)]
        (path / "shaders" / "src").mkdir(parents=True)
        subprocess.run(["git", "init", "-q", str(path)], check=True)
        shas = []
        for content in ("first\n", "second\n"):
            (path / "shaders" / "src" / "index.js").write_text(content)
            subprocess.run(git + ["add", "-A"], check=True)
            subprocess.run(git + ["commit", "-q", "-m", content.strip()], check=True)
            shas.append(subprocess.run(git + ["rev-parse", "HEAD"], check=True,
                                       capture_output=True, text=True).stdout.strip())
        return shas[0], shas[1]

    def test_scripts_test_rejects_a_reference_checkout_that_is_not_at_the_pin(self):
        # GAP-054: a reused or caller-set checkout that contains the pin but has
        # another HEAD stops the run before any gate, naming HEAD and PIN.
        root = self.tmp / "port"
        (root / "scripts").mkdir(parents=True)
        reference = self.tmp / "reference"
        pin, other = self._reference_with_two_commits(reference)
        script = (REPO / "scripts" / "test").read_text()
        pinned = "\n".join(f"const PIN = '{pin}'" if line.startswith("const PIN = '") else line
                           for line in script.splitlines()) + "\n"
        self.assertIn(f"const PIN = '{pin}'", pinned)
        (root / "scripts" / "test").write_text(pinned)
        base_env = {k: v for k, v in os.environ.items()
                    if k not in ("NM_REFERENCE_ROOT", "NM_TEST_REFERENCE", "NM_CHANGED_FILES")}

        def run_test(**env):
            return subprocess.run(["node", str(root / "scripts" / "test")],
                                  env={**base_env, **env}, capture_output=True, text=True)

        for variable in ("NM_REFERENCE_ROOT", "NM_TEST_REFERENCE"):
            with self.subTest(variable=variable):
                result = run_test(**{variable: str(reference)})
                output = result.stdout + result.stderr
                self.assertEqual(result.returncode, 1, output)
                self.assertIn(f"HEAD {other}", output)
                self.assertIn(f"PIN {pin}", output)
                self.assertNotIn("FAIL: node", output)

        # The default checkout belongs to the script: it moves to the pin, then
        # the gates run (they fail here, because this scratch port has none).
        default = self.tmp / f"noisemaker-reference-{pin[:12]}"
        subprocess.run(["git", "clone", "--no-hardlinks", "-q", str(reference), str(default)], check=True)
        result = run_test(TMPDIR=str(self.tmp))
        output = result.stdout + result.stderr
        self.assertIn(f"reference checkout: {default} (HEAD {pin})", output)
        self.assertIn("FAIL: node parity/check_shaders.mjs", output)

        # A caller-set checkout at the pin passes the revision check.
        subprocess.run(["git", "-C", str(reference), "checkout", "-q", pin], check=True)
        result = run_test(NM_REFERENCE_ROOT=str(reference))
        output = result.stdout + result.stderr
        self.assertIn(f"reference checkout: {reference} (HEAD {pin})", output)

    def test_scripts_test_uses_the_system_temp_directory_without_tmpdir(self):
        root = self.tmp / "port"
        (root / "scripts").mkdir(parents=True)
        reference = self.tmp / "reference"
        pin, _ = self._reference_with_two_commits(reference)
        script = (REPO / "scripts" / "test").read_text()
        pinned = "\n".join(f"const PIN = '{pin}'" if line.startswith("const PIN = '") else line
                           for line in script.splitlines()) + "\n"
        # Keep a broken cache selection local too: no test may clone over the network.
        pinned = pinned.replace("https://github.com/noisefactorllc/noisemaker.git", reference.as_uri())
        (root / "scripts" / "test").write_text(pinned)
        system_temp = self.tmp / "system-temp"
        system_temp.mkdir()
        default = system_temp / f"noisemaker-reference-{pin[:12]}"
        subprocess.run(["git", "clone", "--no-hardlinks", "-q", str(reference), str(default)], check=True)
        legacy = Path(subprocess.run(
            ["node", "-p", f"require('node:path').resolve('/tmp', 'noisemaker-reference-{pin[:12]}')"],
            cwd=root, check=True, capture_output=True, text=True,
        ).stdout.strip())
        existed = legacy.exists()
        base_env = {k: v for k, v in os.environ.items()
                    if k not in ("NM_REFERENCE_ROOT", "NM_TEST_REFERENCE", "NM_CHANGED_FILES",
                                 "TMPDIR", "TMP", "TEMP")}
        try:
            result = subprocess.run(
                ["node", str(root / "scripts" / "test")], cwd=root,
                env={**base_env, "TMP": str(system_temp), "TEMP": str(system_temp),
                     "NM_CHANGED_FILES": "docs/readme.md", "GIT_ALLOW_PROTOCOL": "file"},
                capture_output=True, text=True,
            )
            output = result.stdout + result.stderr
            self.assertEqual(result.returncode, 0, output)
            self.assertIn(f"reference checkout: {default} (HEAD {pin})", output)
            self.assertIn("no parity suite component exercises the changed paths", output)
        finally:
            if not existed and legacy.exists():
                remove_fixture_tree(legacy)

    def test_scripts_test_changed_files_selection_runs_only_the_exercising_components(self):
        # The operator changed-files rule: with NM_CHANGED_FILES set, only the
        # suite components that exercise those paths run; with it unset, the
        # whole suite runs. The scratch port has no parity/ or tools/ files, so
        # every selected component fails with its own "FAIL:" line, which makes
        # the selection observable without a working gate.
        root = self.tmp / "port"
        (root / "scripts").mkdir(parents=True)
        (root / "parity").mkdir()
        reference = self.tmp / "reference"
        pin, _ = self._reference_with_two_commits(reference)
        script = (REPO / "scripts" / "test").read_text()
        pinned = "\n".join(f"const PIN = '{pin}'" if line.startswith("const PIN = '") else line
                           for line in script.splitlines()) + "\n"
        (root / "scripts" / "test").write_text(pinned)
        # A passing stub for the first gate lets the run reach the next gate
        # despite scripts/test exiting on the first failure.
        (root / "parity" / "check_shaders.mjs").write_text("process.stdout.write('stub ok\\n')\n")
        default = self.tmp / f"noisemaker-reference-{pin[:12]}"
        subprocess.run(["git", "clone", "--no-hardlinks", "-q", str(reference), str(default)], check=True)
        base_env = {k: v for k, v in os.environ.items()
                    if k not in ("NM_REFERENCE_ROOT", "NM_TEST_REFERENCE", "NM_CHANGED_FILES")}

        def run_test(**env):
            return subprocess.run(["node", str(root / "scripts" / "test")],
                                  env={**base_env, "TMPDIR": str(self.tmp), **env},
                                  capture_output=True, text=True)

        # A shader change selects the shaders gate but not the other gates:
        # the stub shaders gate passes and the run stops at the coverage step,
        # so no definitions or effects-ui failure can appear.
        result = run_test(NM_CHANGED_FILES="qt/noisemaker/shaders/effects/foo.frag")
        output = result.stdout + result.stderr
        self.assertNotIn("FAIL: node parity/check_definitions.mjs", output)
        self.assertNotIn("FAIL: node parity/check_effects_ui.mjs", output)

        # A C++ test path selects the ctest layer; this scratch port has no qt/
        # tree, so the run cannot verify the change and fails.
        result = run_test(NM_CHANGED_FILES="qt/tests/test_validator.cpp")
        output = result.stdout + result.stderr
        self.assertNotEqual(result.returncode, 0, output)
        self.assertIn("scripts/test: C++ layer cannot run: this checkout has no qt/ source tree", output)
        self.assertNotIn("FAIL: node", output)

        # A change to the entrypoint itself selects every component: the run
        # passes the stub shaders gate and reaches the definitions gate.
        result = run_test(NM_CHANGED_FILES="scripts/test")
        output = result.stdout + result.stderr
        self.assertIn("FAIL: node parity/check_definitions.mjs", output)

        # Unset: the whole suite runs, exactly as before the rule.
        result = run_test()
        output = result.stdout + result.stderr
        self.assertIn("FAIL: node parity/check_definitions.mjs", output)

    def test_scripts_test_runs_the_ctest_layer_for_changed_qt_paths(self):
        # A changed qt/ path selects the ctest layer. The scratch port carries a
        # stub CMake project so the build and ctest steps run without Qt: one
        # test target for a changed qt/tests/test_*.cpp, the whole suite for any
        # other qt/ path.
        root = self.tmp / "port"
        (root / "scripts").mkdir(parents=True)
        (root / "qt" / "tests").mkdir(parents=True)
        reference = self.tmp / "reference"
        pin, _ = self._reference_with_two_commits(reference)
        script = (REPO / "scripts" / "test").read_text()
        pinned = "\n".join(f"const PIN = '{pin}'" if line.startswith("const PIN = '") else line
                           for line in script.splitlines()) + "\n"
        pinned = pinned.replace("https://github.com/noisefactorllc/noisemaker.git", reference.as_uri())
        (root / "scripts" / "test").write_text(pinned)
        (root / "qt" / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.16)\n"
            "project(stub CXX)\n"
            "enable_testing()\n"
            "option(NM_QT_BUILD_QUICK \"quick\" OFF)\n"
            "add_executable(test_stub stub.cpp)\n"
            "add_test(NAME test_stub COMMAND test_stub)\n"
            "add_executable(test_other other.cpp)\n"
            "add_test(NAME test_other COMMAND test_other)\n"
            "if(NM_QT_BUILD_QUICK)\n"
            "    add_executable(test_quick other.cpp)\n"
            "    add_test(NAME test_quick_item COMMAND test_quick)\n"
            "endif()\n"
        )
        for name in ("stub", "other"):
            (root / "qt" / f"{name}.cpp").write_text("int main() { return 0; }\n")
            (root / "qt" / "tests" / f"test_{name}.cpp").write_text("// placeholder\n")
        default = self.tmp / f"noisemaker-reference-{pin[:12]}"
        subprocess.run(["git", "clone", "--no-hardlinks", "-q", str(reference), str(default)], check=True)
        base_env = {k: v for k, v in os.environ.items()
                    if not k.startswith("NM_") and not k.startswith("CMAKE_")}

        def run_test(**env):
            return subprocess.run(["node", str(root / "scripts" / "test")],
                                  env={**base_env, "TMPDIR": str(self.tmp), "GIT_ALLOW_PROTOCOL": "file", **env},
                                  capture_output=True, text=True)

        # One changed test file runs that one ctest test and leaves the other one out.
        result = run_test(NM_CHANGED_FILES="qt/tests/test_stub.cpp", NM_QT_BUILD_DIR=str(self.tmp / "b1"))
        output = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, output)
        self.assertRegex(output, r"1/1 Test #1: test_stub \.+ +Passed")
        self.assertRegex(output, r"100% tests passed(, 0 tests failed)? out of 1")
        self.assertNotIn("test_other", output)

        # Any other changed qt/ path runs the whole suite, both tests.
        result = run_test(NM_CHANGED_FILES="qt/noisemaker/runtime/audio_state.cpp", NM_QT_BUILD_DIR=str(self.tmp / "b2"))
        output = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, output)
        for name in ("test_stub", "test_other", "test_quick_item"):
            self.assertRegex(output, rf"Test #[0-9]+: {name} \.+ +Passed")
        self.assertRegex(output, r"100% tests passed(, 0 tests failed)? out of 3")
        # A path outside qt/ leaves the C++ layer out entirely.
        result = run_test(NM_CHANGED_FILES="docs/readme.md", NM_QT_BUILD_DIR=str(self.tmp / "b4"))
        output = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, output)
        self.assertIn("no parity suite component exercises the changed paths", output)
        self.assertNotIn("Test project", output)
        self.assertFalse((self.tmp / "b4").exists(), output)

        (root / "qt" / "stub.cpp").write_text("int main() { return 1; }\n")
        result = run_test(NM_CHANGED_FILES="qt/tests/test_stub.cpp", NM_QT_BUILD_DIR=str(self.tmp / "b5"))
        output = result.stdout + result.stderr
        self.assertNotEqual(result.returncode, 0, output)
        self.assertNotIn("100% tests passed", output)
        (root / "qt" / "stub.cpp").write_text("int main() { return 0; }\n")

        # A failed configure fails the run instead of reporting success.
        (root / "qt" / "CMakeLists.txt").write_text("this is not cmake\n")
        result = run_test(NM_CHANGED_FILES="qt/tests/test_stub.cpp", NM_QT_BUILD_DIR=str(self.tmp / "b3"))
        output = result.stdout + result.stderr
        self.assertNotEqual(result.returncode, 0, output)
        self.assertIn("scripts/test: C++ layer cannot run: cmake could not configure qt/", output)

    def test_fixture_coverage_rejects_a_reference_checkout_that_is_not_at_the_commit(self):
        reference = self.tmp / "reference"
        pin, other = self._reference_with_two_commits(reference)
        result = subprocess.run(
            ["node", str(REPO / "tools" / "fixture-coverage.mjs"), "--check", "--reference-commit", pin],
            env={**os.environ, "NM_REFERENCE_ROOT": str(reference)},
            capture_output=True, text=True,
        )
        output = result.stdout + result.stderr
        self.assertEqual(result.returncode, 1, output)
        self.assertIn(f"HEAD {other}", output)
        self.assertIn(f"--reference-commit {pin}", output)
        self.assertNotIn("COVERAGE", output)

    def _summary_port(self, root, host_os):
        """A scratch port for scripts/parity-summary: one case, a fake sweep that records
        its environment, and a bin/ directory with a fake uname that reports host_os."""
        parity = root / "parity"
        (root / "scripts").mkdir(parents=True)
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        (parity / ".venv" / "bin").mkdir(parents=True)
        (parity / ".venv" / "bin" / "python").write_text("#!/bin/sh\n")
        (parity / ".venv" / "bin" / "python").chmod(0o755)
        shutil.copy2(REPO / "scripts" / "parity-summary", root / "scripts" / "parity-summary")
        (parity / "programs" / "case.dsl").write_text("noise().write(o0)\n")
        (parity / "out" / "case.golden.png").write_bytes(b"same")
        (parity / "out" / "case.candidate.png").write_bytes(b"same")
        row = {"program": "case", "verdict": "PASS", "max_abs_diff": 0, "ssim": 1.0,
               "policy": {"tolerance": 2.001, "ssim_min": 0.98}}
        (parity / "fake-ledger.json").write_text(json.dumps([row]))
        (parity / "sweep.sh").write_text(
            "#!/bin/sh\n"
            "env > \"$(dirname \"$0\")/sweep-env.txt\"\n"
            "cp \"$(dirname \"$0\")/fake-ledger.json\" \"$LEDGER_PATH\"\n"
        )
        bin_dir = root / "bin"
        bin_dir.mkdir()
        (bin_dir / "uname").write_text(f"#!/bin/sh\necho {host_os}\n")
        (bin_dir / "uname").chmod(0o755)
        return parity, bin_dir

    def _fake_playwright(self, node_modules):
        """node_modules with a loaded playwright package and a .bin/playwright that
        resolves to another package (@playwright/test) installing another Chromium build."""
        loaded = node_modules / "playwright"
        loaded.mkdir(parents=True)
        (loaded / "package.json").write_text(json.dumps({
            "name": "playwright", "version": "9.9.1", "main": "index.js",
            "exports": {".": "./index.js", "./package.json": "./package.json"}}))
        def chrome(build):
            return f"require('path').join(process.env.PLAYWRIGHT_BROWSERS_PATH, '{build}', 'chrome')"

        def install(build):
            return ("const fs = require('fs'), path = require('path')\n"
                    "if (process.argv[2] === 'install' && process.argv[3] === 'chromium') {\n"
                    "  const exe = " + chrome(build) + "\n"
                    "  fs.mkdirSync(path.dirname(exe), { recursive: true })\n"
                    "  fs.writeFileSync(exe, '')\n"
                    "}\n")
        (loaded / "index.js").write_text(
            "module.exports = { chromium: { executablePath: () => " + chrome("chromium-9991") + " } }\n")
        (loaded / "cli.js").write_text(install("chromium-9991"))
        other = node_modules / "@playwright" / "test"
        other.mkdir(parents=True)
        (other / "cli.js").write_text(install("chromium-9992"))
        (node_modules / ".bin").mkdir()
        (node_modules / ".bin" / "playwright").write_text(
            "#!/bin/sh\nexec node \"$(dirname \"$0\")/../@playwright/test/cli.js\" \"$@\"\n")
        (node_modules / ".bin" / "playwright").chmod(0o755)

    def _summary_env(self, bin_dir, **extra):
        cleared = ("NM_REFERENCE_ROOT", "PLAYWRIGHT_BROWSERS_PATH", "SHADE_HEADLESS", "DISPLAY",
                   "QT_QPA_PLATFORM", "NM_GOLDEN_CHROMIUM_ARGS", "LIBGL_ALWAYS_SOFTWARE",
                   "QT_MAC_DISABLE_FOREGROUND_APPLICATION_TRANSFORM")
        env = {k: v for k, v in os.environ.items() if k not in cleared}
        env.update({"PATH": f"{bin_dir}{os.pathsep}{os.environ['PATH']}", "NM_RENDER": shell_true()})
        env.update(extra)
        return env

    def test_summary_installs_the_lockfile_playwright_and_its_own_chromium(self):
        # GAP-053: with no reference node_modules and an empty browser cache, the
        # bootstrap runs npm ci (the reference lockfile versions) and installs
        # Chromium with the CLI of the playwright package that the minter loads.
        root = self.tmp / "port"
        parity, bin_dir = self._summary_port(root, "Linux")
        reference = self.tmp / "reference"
        reference.mkdir()
        (reference / "package.json").write_text('{"name": "fake-reference", "private": true}\n')
        template = self.tmp / "lockfile-node_modules"
        self._fake_playwright(template)
        npm_log = self.tmp / "npm.log"
        (bin_dir / "npm").write_text(
            "#!/bin/sh\n"
            f"echo \"$*\" >> '{npm_log}'\n"
            f"[ \"$1\" = ci ] && cp -R '{template}' node_modules\n"
            "exit 0\n"
        )
        (bin_dir / "npm").chmod(0o755)
        browsers = self.tmp / "browsers"
        result = subprocess.run(
            [shell_bash(), shell_path(root / "scripts" / "parity-summary"), "case"],
            env=self._summary_env(bin_dir, NM_REFERENCE_ROOT=str(reference),
                                  PLAYWRIGHT_BROWSERS_PATH=str(browsers), DISPLAY=":99"),
            capture_output=True, text=True,
        )
        output = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, output)
        self.assertEqual([line.split()[0] for line in npm_log.read_text().splitlines()], ["ci"])
        self.assertNotIn("playwright@", npm_log.read_text())
        self.assertTrue((browsers / "chromium-9991" / "chrome").exists(), output)
        self.assertFalse((browsers / "chromium-9992").exists(), output)
        self.assertIn("[SWEEP] running the canonical fresh sweep", output)
        self.assertIn('"expected":1,"executed":1', result.stdout)

        # A prepared reference whose .bin/playwright is another package: the
        # browser install still uses the loaded package (npx would install 9992).
        browsers = self.tmp / "browsers-second"
        result = subprocess.run(
            [shell_bash(), shell_path(root / "scripts" / "parity-summary"), "case"],
            env=self._summary_env(bin_dir, NM_REFERENCE_ROOT=str(reference),
                                  PLAYWRIGHT_BROWSERS_PATH=str(browsers), DISPLAY=":99"),
            capture_output=True, text=True,
        )
        output = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, output)
        self.assertEqual(len(npm_log.read_text().splitlines()), 1)
        self.assertTrue((browsers / "chromium-9991" / "chrome").exists(), output)
        self.assertFalse((browsers / "chromium-9992").exists(), output)

    def test_summary_selects_the_apple_gpu_route_on_macos(self):
        # GAP-059: on macOS the defaults are the Apple GPU route (cocoa, ANGLE
        # Metal), no X display is needed, and the caller must choose
        # SHADE_HEADLESS because headed minting opens a visible window.
        root = self.tmp / "port"
        parity, bin_dir = self._summary_port(root, "Darwin")
        reference = self.tmp / "reference"
        self._fake_playwright(reference / "node_modules")
        browsers = self.tmp / "browsers"
        (browsers / "chromium-9991").mkdir(parents=True)
        (browsers / "chromium-9991" / "chrome").write_text("")

        def run_summary(**extra):
            (parity / "sweep-env.txt").unlink(missing_ok=True)
            return subprocess.run(
                [shell_bash(), shell_path(root / "scripts" / "parity-summary"), "case"],
                env=self._summary_env(bin_dir, NM_REFERENCE_ROOT=str(reference),
                                      PLAYWRIGHT_BROWSERS_PATH=str(browsers), **extra),
                capture_output=True, text=True,
            )

        def sweep_env():
            lines = (parity / "sweep-env.txt").read_text().splitlines()
            return dict(line.split("=", 1) for line in lines if "=" in line)

        unchosen = run_summary()
        self.assertEqual(unchosen.returncode, 2, unchosen.stdout + unchosen.stderr)
        self.assertIn("SHADE_HEADLESS=0", unchosen.stderr)
        self.assertIn("SHADE_HEADLESS=1", unchosen.stderr)
        self.assertIn('"skip":1', unchosen.stdout)
        self.assertFalse((parity / "sweep-env.txt").exists())

        headless = run_summary(SHADE_HEADLESS="1")
        self.assertEqual(headless.returncode, 0, headless.stdout + headless.stderr)
        env = sweep_env()
        self.assertEqual(env["QT_QPA_PLATFORM"], "cocoa")
        self.assertEqual(env["NM_GOLDEN_CHROMIUM_ARGS"],
                         "--use-gl=angle --use-angle=metal --ignore-gpu-blocklist")
        self.assertEqual(env["LIBGL_ALWAYS_SOFTWARE"], "0")
        self.assertEqual(env["SHADE_HEADLESS"], "1")
        self.assertEqual(env["QT_MAC_DISABLE_FOREGROUND_APPLICATION_TRANSFORM"], "1")
        self.assertNotIn("DISPLAY", env)

        override = run_summary(SHADE_HEADLESS="1", QT_QPA_PLATFORM="offscreen")
        self.assertEqual(override.returncode, 0, override.stdout + override.stderr)
        self.assertEqual(sweep_env()["QT_QPA_PLATFORM"], "offscreen")

        (bin_dir / "uname").write_text("#!/bin/sh\necho Linux\n")
        linux = run_summary(DISPLAY=":99")
        self.assertEqual(linux.returncode, 0, linux.stdout + linux.stderr)
        env = sweep_env()
        self.assertEqual(env["QT_QPA_PLATFORM"], "xcb")
        self.assertEqual(env["NM_GOLDEN_CHROMIUM_ARGS"],
                         "--use-gl=angle --use-angle=gl --ignore-gpu-blocklist")
        self.assertEqual(env["LIBGL_ALWAYS_SOFTWARE"], "1")
        self.assertEqual(env["SHADE_HEADLESS"], "0")

    def test_sweep_prints_the_renderer_error_when_nm_render_fails_to_start(self):
        # GAP-059: the render log filters keep only RENDERED/ERROR lines; a renderer
        # that aborts before it renders (no Qt platform plugin) must still be named.
        parity = self.tmp / "parity"
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        for helper in ("sweep.sh", "write-ledger.py", "make-batch-manifest.py"):
            shutil.copy2(REPO / "parity" / helper, parity / helper)
        (parity / "programs" / "noise.dsl").write_text("noise().write(o0)\n")
        (parity / "out" / "noise.golden.png").touch()
        (parity / "out" / "noise.graph.json").write_text("{}")
        (parity / "run.sh").write_text("#!/bin/sh\necho '[FAIL] noise: no candidate'\nexit 1\n")
        renderer = self.tmp / "fake-nm-render"
        renderer.write_text(
            "#!/bin/sh\n"
            "echo 'qt.qpa.plugin: Could not find the Qt platform plugin \"xcb\" in \"\"' >&2\n"
            "echo 'Available platform plugins are: offscreen, minimal, cocoa.' >&2\n"
            "exit 134\n"
        )
        renderer.chmod(0o755)
        result = subprocess.run(
            [shell_bash(), shell_path(parity / "sweep.sh")],
            env={**os.environ, "NM_RENDER": shell_path(renderer), "SKIP_GOLDEN": "1",
                 "LEDGER_PATH": str(self.tmp / "ledger.json")},
            capture_output=True, text=True,
        )
        output = result.stdout + result.stderr
        self.assertNotEqual(result.returncode, 0, output)
        self.assertIn("nm-render --batch-manifest exited 134", output)
        self.assertIn('Could not find the Qt platform plugin "xcb"', output)
        self.assertIn("Available platform plugins are: offscreen, minimal, cocoa.", output)

    def test_sweep_rejects_failed_golden_mint_even_with_stale_passing_images(self):
        for name in ("chrome", "navierStokes"):
            with self.subTest(name=name):
                root = self.tmp / name
                parity = root / "parity"
                (parity / "programs").mkdir(parents=True)
                (parity / "out").mkdir()
                (root / "bin").mkdir()
                shutil.copy2(REPO / "parity" / "sweep.sh", parity / "sweep.sh")
                (parity / "programs" / f"{name}.dsl").write_text("noise().write(o0)\n")
                (parity / "out" / f"{name}.golden.png").write_bytes(b"stale golden")
                (parity / "out" / f"{name}.candidate.png").write_bytes(b"stale candidate")
                node = root / "bin" / "node"
                node.write_text("#!/bin/sh\nexit 17\n")
                node.chmod(0o755)
                (parity / "run.sh").write_text("#!/bin/sh\necho '[PASS] chrome: stale comparison'\n")
                (parity / "run_samples.sh").write_text(
                    "#!/bin/sh\necho '=== SAMPLES: navierStokes 6/6 pass (stale) ==='\n"
                )
                (parity / "write-ledger.py").write_text("raise SystemExit(0)\n")
                result = subprocess.run(
                    [shell_bash(), shell_path(parity / "sweep.sh"), name],
                    env={**os.environ, "PATH": f"{root / 'bin'}{os.pathsep}{os.environ['PATH']}",
                         "NM_RENDER": shell_true(), "SKIP_RENDER": "1"},
                    capture_output=True, text=True,
                )
                self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn("golden mint", result.stdout + result.stderr)

    def test_sweep_exits_nonzero_when_a_case_fails(self):
        parity = self.tmp / "parity"
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        shutil.copy2(REPO / "parity" / "sweep.sh", parity / "sweep.sh")
        shutil.copy2(REPO / "parity" / "write-ledger.py", parity / "write-ledger.py")
        shutil.copy2(REPO / "parity" / "make-batch-manifest.py", parity / "make-batch-manifest.py")
        (parity / "programs" / "forcedFailure.dsl").write_text(
            "noise().chrome().write(o0)\n"
        )
        (parity / "out" / "forcedFailure.golden.png").touch()
        runner = parity / "run.sh"
        runner.write_text(
            "#!/usr/bin/env bash\n"
            "echo '[FAIL] forcedFailure: injected comparator failure'\n"
            "exit 1\n"
        )
        runner.chmod(0o755)

        result = subprocess.run(
            [shell_bash(), shell_path(parity / "sweep.sh")],
            env={**os.environ, "NM_RENDER": "/bin/false", "SKIP_GOLDEN": "1"},
            capture_output=True,
            text=True,
        )

        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("FAILED: forcedFailure", result.stdout)
        ledger = json.loads((parity / "ledger.json").read_text())
        self.assertEqual(ledger[0]["program"], "forcedFailure")
        self.assertEqual(ledger[0]["verdict"], "FAIL")
        self.assertFalse(ledger[0]["passed"])
        self.assertIn("comparison", ledger[0]["policy"]["reason"])

    def test_sweep_counts_a_required_dsl_with_no_golden_as_failure(self):
        parity = self.tmp / "parity"
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        for helper in ("sweep.sh", "write-ledger.py", "make-batch-manifest.py"):
            shutil.copy2(REPO / "parity" / helper, parity / helper)
        (parity / "programs" / "missingGolden.dsl").write_text(
            "noise().chrome().write(o0)\n"
        )

        result = subprocess.run(
            [shell_bash(), shell_path(parity / "sweep.sh")],
            env={**os.environ, "NM_RENDER": "/bin/false", "SKIP_RENDER": "1", "SKIP_GOLDEN": "1"},
            capture_output=True,
            text=True,
        )

        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("no golden", result.stdout.lower())
        ledger = json.loads((parity / "ledger.json").read_text())
        self.assertEqual(ledger[0]["program"], "missingGolden")
        self.assertEqual(ledger[0]["verdict"], "FAIL")

    def test_sweep_scope_args_limit_the_cases_swept_and_graded(self):
        parity = self.tmp / "parity"
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        for helper in ("sweep.sh", "write-ledger.py", "make-batch-manifest.py"):
            shutil.copy2(REPO / "parity" / helper, parity / helper)
        (parity / "programs" / "scopedFailure.dsl").write_text(
            "noise().chrome().write(o0)\n"
        )
        (parity / "programs" / "unscopedOk.dsl").write_text(
            "noise().chrome().write(o0)\n"
        )
        (parity / "out" / "scopedFailure.golden.png").touch()
        runner = parity / "run.sh"
        runner.write_text(
            "#!/usr/bin/env bash\n"
            "echo '[FAIL] scopedFailure: injected comparator failure'\n"
            "exit 1\n"
        )
        runner.chmod(0o755)

        result = subprocess.run(
            [shell_bash(), shell_path(parity / "sweep.sh"), "scopedFailure"],
            env={**os.environ, "NM_RENDER": "/bin/false", "SKIP_GOLDEN": "1"},
            capture_output=True,
            text=True,
        )

        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("FAILED: scopedFailure", result.stdout)
        self.assertNotIn("unscopedOk", result.stdout)
        ledger = json.loads((parity / "ledger.json").read_text())
        self.assertEqual([row["program"] for row in ledger], ["scopedFailure"])

    def test_sweep_scope_args_accept_multiple_case_ids(self):
        # The gap-record path (scripts/parity-summary) passes several case ids;
        # write-ledger.py takes them as one --scope value, not as words.
        parity = self.tmp / "parity"
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        for helper in ("sweep.sh", "write-ledger.py", "make-batch-manifest.py"):
            shutil.copy2(REPO / "parity" / helper, parity / helper)
        for name in ("scopedOk1", "scopedOk2"):
            (parity / "programs" / f"{name}.dsl").write_text(
                "noise().chrome().write(o0)\n"
            )
        (parity / "programs" / "unscopedOk.dsl").write_text(
            "noise().chrome().write(o0)\n"
        )
        for name in ("scopedOk1", "scopedOk2"):
            (parity / "out" / f"{name}.golden.png").touch()
            (parity / "out" / f"{name}.report.json").write_text(
                '{"name": "%s", "passed": true, "tolerance": 2.001, '
                '"ssim_min": 0.98, "max_abs_diff": 0.0, "ssim": 1.0, '
                '"mean_abs_diff": 0.0}\n' % name
            )
        runner = parity / "run.sh"
        runner.write_text(
            "#!/usr/bin/env bash\n"
            "echo '[PASS] scoped case: max 0'\n"
            "exit 0\n"
        )
        runner.chmod(0o755)

        result = subprocess.run(
            [shell_bash(), shell_path(parity / "sweep.sh"), "scopedOk1", "scopedOk2"],
            env={**os.environ, "NM_RENDER": "/bin/false", "SKIP_GOLDEN": "1"},
            capture_output=True,
            text=True,
        )

        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn("FAILED", result.stdout)
        self.assertIn("scopedOk1", result.stdout)
        self.assertIn("scopedOk2", result.stdout)
        self.assertNotIn("unscopedOk", result.stdout)
        ledger = json.loads((parity / "ledger.json").read_text())
        self.assertEqual(
            [row["program"] for row in ledger], ["scopedOk1", "scopedOk2"]
        )

    def test_write_ledger_scope_rejects_ids_with_no_dsl_on_disk(self):
        parity = self.tmp / "parity"
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        shutil.copy2(REPO / "parity" / "write-ledger.py", parity / "write-ledger.py")
        (parity / "programs" / "realCase.dsl").write_text(
            "noise().chrome().write(o0)\n"
        )
        results = parity / "results.tsv"
        results.write_text("realCase\tFAIL\t2.001\t0.98\tcomparison failed\n")

        result = subprocess.run(
            [
                "python3", str(parity / "write-ledger.py"),
                "--root", str(self.tmp),
                "--results", str(results),
                "--output", str(parity / "ledger.json"),
                "--scope", "realCase ghostCase",
            ],
            capture_output=True,
            text=True,
        )

        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("ghostCase", result.stdout + result.stderr)

    def test_write_ledger_scope_rejects_a_scope_case_without_a_row(self):
        parity = self.tmp / "parity"
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        shutil.copy2(REPO / "parity" / "write-ledger.py", parity / "write-ledger.py")
        for name in ("scopedOne", "scopedTwo"):
            (parity / "programs" / f"{name}.dsl").write_text("noise().chrome().write(o0)\n")
        results = parity / "results.tsv"
        results.write_text("scopedOne\tDEFER\t255\t0\touter input\n")

        result = subprocess.run(
            [
                "python3", str(parity / "write-ledger.py"),
                "--root", str(self.tmp),
                "--results", str(results),
                "--output", str(parity / "ledger.json"),
                "--scope", "scopedOne scopedTwo",
            ],
            capture_output=True,
            text=True,
        )

        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("scopedTwo", result.stdout + result.stderr)

    def test_write_ledger_scope_rejects_a_row_outside_the_scope(self):
        parity = self.tmp / "parity"
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        shutil.copy2(REPO / "parity" / "write-ledger.py", parity / "write-ledger.py")
        for name in ("scopedOne", "otherCase"):
            (parity / "programs" / f"{name}.dsl").write_text("noise().chrome().write(o0)\n")
        results = parity / "results.tsv"
        results.write_text("scopedOne\tDEFER\t255\t0\touter input\n"
                           "otherCase\tDEFER\t255\t0\touter input\n")

        result = subprocess.run(
            [
                "python3", str(parity / "write-ledger.py"),
                "--root", str(self.tmp),
                "--results", str(results),
                "--output", str(parity / "ledger.json"),
                "--scope", "scopedOne",
            ],
            capture_output=True,
            text=True,
        )

        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("otherCase", result.stdout + result.stderr)

    def test_write_ledger_scope_rejects_a_duplicate_row(self):
        parity = self.tmp / "parity"
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        shutil.copy2(REPO / "parity" / "write-ledger.py", parity / "write-ledger.py")
        (parity / "programs" / "scopedOne.dsl").write_text("noise().chrome().write(o0)\n")
        results = parity / "results.tsv"
        results.write_text("scopedOne\tDEFER\t255\t0\touter input\n"
                           "scopedOne\tDEFER\t255\t0\touter input\n")

        result = subprocess.run(
            [
                "python3", str(parity / "write-ledger.py"),
                "--root", str(self.tmp),
                "--results", str(results),
                "--output", str(parity / "ledger.json"),
                "--scope", "scopedOne",
            ],
            capture_output=True,
            text=True,
        )

        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("more than one ledger row", result.stdout + result.stderr)

    def test_sweep_records_chaos_as_distinct_from_policy_skip(self):
        parity = self.tmp / "parity"
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        for helper in ("sweep.sh", "write-ledger.py", "make-batch-manifest.py"):
            shutil.copy2(REPO / "parity" / helper, parity / helper)
        (parity / "programs" / "syntheticChaos.dsl").write_text(
            "noise().chrome().write(o0)\n"
        )

        result = subprocess.run(
            [shell_bash(), shell_path(parity / "sweep.sh")],
            env={
                **os.environ,
                "NM_RENDER": "/bin/false",
                "SKIP_GOLDEN": "1",
                "NM_EXTRA_CHAOS": "syntheticChaos",
            },
            capture_output=True,
            text=True,
        )

        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        ledger = json.loads((parity / "ledger.json").read_text())
        self.assertEqual(ledger[0]["verdict"], "CHAOS")
        self.assertFalse(ledger[0]["passed"])
        self.assertTrue(ledger[0]["skipped"])
        self.assertIn("non-determinism", ledger[0]["policy"]["reason"])

    def test_sweep_records_defer_as_distinct_from_policy_skip(self):
        parity = self.tmp / "parity"
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        for helper in ("sweep.sh", "write-ledger.py", "make-batch-manifest.py"):
            shutil.copy2(REPO / "parity" / helper, parity / helper)
        (parity / "programs" / "syntheticDefer.dsl").write_text(
            "noise().chrome().write(o0)\n"
        )

        result = subprocess.run(
            [shell_bash(), shell_path(parity / "sweep.sh")],
            env={
                **os.environ,
                "NM_RENDER": "/bin/false",
                "SKIP_GOLDEN": "1",
                "NM_EXTRA_DEFER": "syntheticDefer",
            },
            capture_output=True,
            text=True,
        )

        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        ledger = json.loads((parity / "ledger.json").read_text())
        self.assertEqual(ledger[0]["verdict"], "DEFER")
        self.assertFalse(ledger[0]["passed"])
        self.assertTrue(ledger[0]["skipped"])
        self.assertIn("external input", ledger[0]["policy"]["reason"])
        # DEFER must never silently consume a golden/candidate render slot --
        # neither file should exist (PHASE 1/2 both exclude DEFER names).
        self.assertFalse((parity / "out" / "syntheticDefer.golden.png").exists())
        self.assertFalse((parity / "out" / "syntheticDefer.candidate.png").exists())

    def test_ledger_marks_only_explicit_bounded_exceptions_near(self):
        parity = self.tmp / "parity"
        (parity / "out").mkdir(parents=True)
        shutil.copy2(REPO / "parity" / "write-ledger.py", parity / "write-ledger.py")
        (parity / "out" / "edge.report.json").write_text(json.dumps({
            "name": "edge",
            "passed": True,
            "max_abs_diff": 3,
            "mean_abs_diff": 0.01,
            "ssim": 0.999,
            "tolerance": 8,
            "ssim_min": 0.98,
        }))
        results = self.tmp / "results.tsv"
        results.write_text(
            "edge\tAUTO\t8\t0.98\ttexture-coordinate boundary tie\n"
        )

        subprocess.run([
            "python3", str(parity / "write-ledger.py"),
            "--root", str(self.tmp), "--results", str(results),
            "--output", "parity/ledger.json",
        ], check=True)

        row = json.loads((parity / "ledger.json").read_text())[0]
        self.assertEqual(row["verdict"], "NEAR")
        self.assertTrue(row["passed"])
        self.assertFalse(row["skipped"])
        self.assertEqual(row["policy"]["tolerance"], 8)
        self.assertEqual(row["policy"]["strict_tolerance"], 2.001)

    def test_ledger_records_timed_sample_evidence_instead_of_nonexistent_single_frame(self):
        parity = self.tmp / "parity"
        (parity / "out").mkdir(parents=True)
        (parity / "programs").mkdir()
        shutil.copy2(REPO / "parity" / "write-ledger.py", parity / "write-ledger.py")
        (parity / "programs" / "temporalAberration.dsl").write_text(
            "noise().temporalAberration().write(o0)\n"
        )
        for second, diff in ((10, 1), (20, 2), (30, 1)):
            (parity / "out" / f"temporalAberration.golden.t{second}.png").touch()
            (parity / "out" / f"temporalAberration.candidate.t{second}.png").touch()
            (parity / "out" / f"temporalAberration.report.t{second}.json").write_text(json.dumps({
                "name": f"temporalAberration_t{second}",
                "passed": True,
                "max_abs_diff": diff,
                "mean_abs_diff": 0.1,
                "ssim": 0.9999,
                "tolerance": 2.001,
                "ssim_min": 0.98,
            }))
        results = self.tmp / "timed-results.tsv"
        results.write_text(
            "temporalAberration\tTIMED\t2.001\t0.98\ttimed delay-line samples passed\n"
        )

        subprocess.run([
            "python3", str(parity / "write-ledger.py"),
            "--root", str(self.tmp), "--results", str(results),
            "--output", "parity/ledger.json",
        ], check=True)

        row = json.loads((parity / "ledger.json").read_text())[0]
        self.assertEqual(row["verdict"], "PASS")
        self.assertEqual(row["max_abs_diff"], 2)
        self.assertEqual(len(row["samples"]), 3)
        self.assertIsInstance(row["golden"], list)
        self.assertTrue(all(Path(self.tmp / path).exists() for path in row["golden"]))

    def test_sweep_routes_navier_stokes_through_six_timed_samples(self):
        parity = self.tmp / "parity"
        (parity / "out").mkdir(parents=True)
        (parity / "programs").mkdir()
        for helper in ("sweep.sh", "write-ledger.py", "make-batch-manifest.py"):
            shutil.copy2(REPO / "parity" / helper, parity / helper)
        (parity / "programs" / "navierStokes.dsl").write_text(
            "noise().navierStokes().write(o0)\n"
        )
        for second in (5, 10, 15, 20, 25, 30):
            (parity / "out" / f"navierStokes.golden.t{second}.png").touch()
            (parity / "out" / f"navierStokes.candidate.t{second}.png").touch()
            (parity / "out" / f"navierStokes.report.t{second}.json").write_text(json.dumps({
                "name": f"navierStokes_t{second}",
                "passed": True,
                "max_abs_diff": 8,
                "mean_abs_diff": 0.1,
                "ssim": 0.9999,
                "tolerance": 10.001,
                "ssim_min": 0.999,
            }))
        runner = parity / "run_samples.sh"
        runner.write_text(
            "#!/usr/bin/env bash\n"
            "echo '=== SAMPLES: navierStokes 6/6 pass (tol=10.001 ssim>=0.999) ==='\n"
        )
        runner.chmod(0o755)

        result = subprocess.run(
            [shell_bash(), shell_path(parity / "sweep.sh")],
            env={**os.environ, "NM_RENDER": "/bin/false", "SKIP_RENDER": "1", "SKIP_GOLDEN": "1"},
            capture_output=True,
            text=True,
        )

        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        row = json.loads((parity / "ledger.json").read_text())[0]
        self.assertEqual(row["program"], "navierStokes")
        self.assertEqual(row["verdict"], "NEAR")
        self.assertEqual(len(row["samples"]), 6)

    def test_batch_manifest_includes_only_names_with_graph_and_clears_stale_candidate(self):
        parity = self.tmp / "parity"
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        manifest_builder = parity / "make-batch-manifest.py"
        shutil.copy2(REPO / "parity" / "make-batch-manifest.py", manifest_builder)
        (parity / "programs" / "withGraph.dsl").write_text("noise().chrome().write(o0)\n")
        (parity / "programs" / "noGraph.dsl").write_text("noise().chrome().write(o0)\n")
        (parity / "out" / "withGraph.graph.json").write_text("{}")
        (parity / "out" / "withGraph.candidate.png").write_text("stale")
        (parity / "out" / "withGraph.golden.png").write_text("golden")
        (parity / "out" / "withGraph.textTex_step_1.png").write_text("host pixels")
        names_file = self.tmp / "names.txt"
        names_file.write_text("withGraph\nnoGraph\n")
        manifest_path = self.tmp / "batch.json"

        result = subprocess.run([
            "python3", str(manifest_builder), "--root", str(self.tmp),
            "--output", str(manifest_path), "--names-file", str(names_file),
            "--size", "256", "--time", "0.25", "--frames", "8",
        ], capture_output=True, text=True)

        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        entries = json.loads(manifest_path.read_text())
        self.assertIsInstance(entries, list)
        self.assertEqual(len(entries), 1)
        entry = entries[0]
        self.assertTrue(entry["graph"].endswith("withGraph.graph.json"))
        self.assertTrue(entry["out"].endswith("withGraph.candidate.png"))
        self.assertEqual(entry["size"], "256x256")
        self.assertEqual(entry["time"], 0.25)
        self.assertEqual(entry["frames"], 8)
        # The host pixels the reference sampled travel with the entry; other
        # PNGs of the same program are not external textures.
        self.assertEqual(entry["externalTextures"],
                         {"textTex_step_1": str(parity / "out" / "withGraph.textTex_step_1.png")})
        # noGraph has no graph.json -- excluded, reported, not silently dropped.
        self.assertIn("noGraph", result.stderr)
        self.assertEqual(result.stdout.strip(), "1")
        # The stale candidate for the INCLUDED entry must be cleared so a
        # subsequent failed render can't be masked by leftover content.
        self.assertFalse((parity / "out" / "withGraph.candidate.png").exists())

    def test_ledger_rejects_timed_report_with_mismatched_policy(self):
        parity = self.tmp / "parity"
        (parity / "out").mkdir(parents=True)
        (parity / "programs").mkdir()
        shutil.copy2(REPO / "parity" / "write-ledger.py", parity / "write-ledger.py")
        (parity / "programs" / "navierStokes.dsl").write_text(
            "noise().navierStokes().write(o0)\n"
        )
        (parity / "out" / "navierStokes.golden.t5.png").touch()
        (parity / "out" / "navierStokes.candidate.t5.png").touch()
        (parity / "out" / "navierStokes.report.t5.json").write_text(json.dumps({
            "name": "navierStokes_t5",
            "passed": True,
            "max_abs_diff": 7,
            "mean_abs_diff": 0.1,
            "ssim": 0.9999,
            "tolerance": 255,
            "ssim_min": 0,
        }))
        results = self.tmp / "timed-results.tsv"
        results.write_text(
            "navierStokes\tTIMED\t10.001\t0.999\ttimed fluid samples passed\n"
        )

        result = subprocess.run([
            "python3", str(parity / "write-ledger.py"),
            "--root", str(self.tmp), "--results", str(results),
            "--output", "parity/ledger.json",
        ], capture_output=True, text=True)

        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        row = json.loads((parity / "ledger.json").read_text())[0]
        self.assertEqual(row["verdict"], "FAIL")

    def test_ledger_mode_comes_from_explicit_effect_arguments(self):
        parity = self.tmp / "parity"
        (parity / "out").mkdir(parents=True)
        (parity / "programs").mkdir()
        shutil.copy2(REPO / "parity" / "write-ledger.py", parity / "write-ledger.py")
        program = "ditherReferenceErrorDiffusion"
        (parity / "programs" / f"{program}.dsl").write_text(
            "noise().dither(type: errorDiffusion).write(o0)\n"
        )
        (parity / "out" / f"{program}.report.json").write_text(json.dumps({
            "name": program,
            "passed": True,
            "max_abs_diff": 1,
            "mean_abs_diff": 0.1,
            "ssim": 0.9999,
            "tolerance": 2.001,
            "ssim_min": 0.98,
        }))
        results = self.tmp / "mode-results.tsv"
        results.write_text(
            f"{program}\tAUTO\t2.001\t0.98\tstrict comparison\n"
        )

        subprocess.run([
            "python3", str(parity / "write-ledger.py"),
            "--root", str(self.tmp), "--results", str(results),
            "--output", "parity/ledger.json",
        ], check=True)

        row = json.loads((parity / "ledger.json").read_text())[0]
        self.assertEqual(row["effect"], "filter/dither")
        self.assertEqual(row["mode"], "type: errorDiffusion")

    def test_ledger_rejects_incomplete_universe(self):
        parity = self.tmp / "parity"
        (parity / "out").mkdir(parents=True)
        (parity / "programs").mkdir()
        shutil.copy2(REPO / "parity" / "write-ledger.py", parity / "write-ledger.py")
        (parity / "programs" / "covered.dsl").write_text("noise().chrome().write(o0)\n")
        (parity / "programs" / "orphaned.dsl").write_text("noise().chrome().write(o0)\n")
        (parity / "out" / "covered.report.json").write_text(json.dumps({
            "name": "covered",
            "passed": True,
            "max_abs_diff": 0,
            "mean_abs_diff": 0,
            "ssim": 1,
            "tolerance": 2.001,
            "ssim_min": 0.98,
        }))
        results = self.tmp / "results.tsv"
        # "orphaned" exists on disk but the sweep never produced a result row
        # for it -- this must be caught, not silently written as a
        # complete-looking, all-PASS ledger (PORTING-GUIDE.md rule 5).
        results.write_text("covered\tAUTO\t2.001\t0.98\tstrict comparison\n")

        result = subprocess.run([
            "python3", str(parity / "write-ledger.py"),
            "--root", str(self.tmp), "--results", str(results),
            "--output", "parity/ledger.json",
        ], capture_output=True, text=True)

        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("UNIVERSE MISMATCH", result.stdout)
        self.assertIn("orphaned", result.stdout)
        ledger = json.loads((parity / "ledger.json").read_text())
        self.assertEqual({row["program"] for row in ledger}, {"covered"})

    def test_ledger_rejects_duplicate_program_row(self):
        # Reviewer-proven blind spot: a --results file that lists ONE program
        # TWICE (nothing missing, nothing extra -- both rows resolve to a
        # real on-disk .dsl) used to pass the universe check silently, since
        # `{row["program"] for row in rows}` collapses duplicates into one
        # set element before the set-equality comparison ever runs. This
        # locks in the fix: row count must equal distinct-program count too.
        parity = self.tmp / "parity"
        (parity / "out").mkdir(parents=True)
        (parity / "programs").mkdir()
        shutil.copy2(REPO / "parity" / "write-ledger.py", parity / "write-ledger.py")
        (parity / "programs" / "chrome.dsl").write_text("noise().chrome().write(o0)\n")
        (parity / "out" / "chrome.report.json").write_text(json.dumps({
            "name": "chrome",
            "passed": True,
            "max_abs_diff": 0,
            "mean_abs_diff": 0,
            "ssim": 1,
            "tolerance": 2.001,
            "ssim_min": 0.98,
        }))
        results = self.tmp / "results.tsv"
        # "chrome" appears twice -- e.g. a sweep.sh case-arm bug that lets one
        # program fall through into both a special case and the generic path.
        results.write_text(
            "chrome\tAUTO\t2.001\t0.98\tstrict comparison\n"
            "chrome\tAUTO\t2.001\t0.98\tstrict comparison\n"
        )

        result = subprocess.run([
            "python3", str(parity / "write-ledger.py"),
            "--root", str(self.tmp), "--results", str(results),
            "--output", "parity/ledger.json",
        ], capture_output=True, text=True)

        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("UNIVERSE MISMATCH", result.stdout)
        self.assertIn("chrome", result.stdout)

    def test_sweep_renders_multiple_cases_in_one_nm_render_launch(self):
        parity = self.tmp / "parity"
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        for helper in ("sweep.sh", "write-ledger.py"):
            shutil.copy2(REPO / "parity" / helper, parity / helper)
        manifest_builder = REPO / "parity" / "make-batch-manifest.py"
        shutil.copy2(manifest_builder, parity / "make-batch-manifest.py")
        for name in ("chrome", "stamp"):
            (parity / "programs" / f"{name}.dsl").write_text(
                f"noise().{name}().write(o0)\n"
            )
            (parity / "out" / f"{name}.golden.png").touch()
            (parity / "out" / f"{name}.graph.json").write_text("{}")

        runner = parity / "run.sh"
        runner.write_text(
            "#!/usr/bin/env bash\n"
            "name=$1\n"
            "printf '%s\\n' \"{\\\"name\\\":\\\"$name\\\",\\\"passed\\\":true,\\\"max_abs_diff\\\":0,\\\"mean_abs_diff\\\":0,\\\"ssim\\\":1,\\\"tolerance\\\":$2,\\\"ssim_min\\\":$3}\" > \"$(dirname \"$0\")/out/$name.report.json\"\n"
            "echo \"[PASS] $name: synthetic batch candidate\"\n"
        )
        runner.chmod(0o755)
        renderer = self.tmp / "fake-nm-render"
        renderer.write_text(
            "#!/usr/bin/env bash\n"
            f"printf 'launch\\n' >> '{shell_path(self.tmp / 'launches')}'\n"
            "manifest=''\n"
            "while [ $# -gt 0 ]; do\n"
            "  if [ \"$1\" = --batch-manifest ]; then manifest=$2; shift 2; else shift; fi\n"
            "done\n"
            # nm-render's REAL manifest is a flat JSON ARRAY of
            # {graph,out,size,time,frames} -- not Godot's {"entries": [...]}.
            "python3 -c 'import json,pathlib,sys; [pathlib.Path(e[\"out\"]).touch() for e in json.load(open(sys.argv[1]))]' \"$manifest\"\n"
        )
        renderer.chmod(0o755)

        result = subprocess.run(
            [shell_bash(), shell_path(parity / "sweep.sh")],
            env={**os.environ, "NM_RENDER": shell_path(renderer), "SKIP_GOLDEN": "1"},
            capture_output=True,
            text=True,
        )

        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual((self.tmp / "launches").read_text().splitlines(), ["launch"])
        ledger = json.loads((parity / "ledger.json").read_text())
        self.assertEqual({row["program"] for row in ledger}, {"chrome", "stamp"})
        self.assertTrue(all(row["verdict"] == "PASS" for row in ledger))

    def test_sweep_renders_the_batch_when_a_case_has_no_graph(self):
        parity = self.tmp / "parity"
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        for helper in ("sweep.sh", "write-ledger.py", "make-batch-manifest.py"):
            shutil.copy2(REPO / "parity" / helper, parity / helper)
        for name in ("withGraph", "noGraph"):
            (parity / "programs" / f"{name}.dsl").write_text("noise().chrome().write(o0)\n")
            (parity / "out" / f"{name}.golden.png").touch()
        (parity / "out" / "withGraph.graph.json").write_text("{}")

        runner = parity / "run.sh"
        runner.write_text(
            "#!/usr/bin/env bash\n"
            "name=$1\n"
            "here=$(dirname \"$0\")\n"
            "if [ ! -f \"$here/out/$name.candidate.png\" ]; then echo \"[FAIL] $name: no candidate\"; exit 1; fi\n"
            "printf '%s\\n' \"{\\\"name\\\":\\\"$name\\\",\\\"passed\\\":true,\\\"max_abs_diff\\\":0,\\\"mean_abs_diff\\\":0,\\\"ssim\\\":1,\\\"tolerance\\\":$2,\\\"ssim_min\\\":$3}\" > \"$here/out/$name.report.json\"\n"
            "echo \"[PASS] $name: synthetic batch candidate\"\n"
        )
        runner.chmod(0o755)
        renderer = self.tmp / "fake-nm-render"
        renderer.write_text(
            "#!/usr/bin/env bash\n"
            f"printf 'launch\\n' >> '{shell_path(self.tmp / 'launches')}'\n"
            "manifest=''\n"
            "while [ $# -gt 0 ]; do\n"
            "  if [ \"$1\" = --batch-manifest ]; then manifest=$2; shift 2; else shift; fi\n"
            "done\n"
            f"cp \"$manifest\" '{shell_path(self.tmp / 'batch.json')}'\n"
            "python3 -c 'import json,pathlib,sys; [pathlib.Path(e[\"out\"]).touch() for e in json.load(open(sys.argv[1]))]' \"$manifest\"\n"
        )
        renderer.chmod(0o755)

        result = subprocess.run(
            [shell_bash(), shell_path(parity / "sweep.sh")],
            env={**os.environ, "NM_RENDER": shell_path(renderer), "SKIP_GOLDEN": "1"},
            capture_output=True,
            text=True,
        )

        self.assertNotIn("integer expression expected", result.stdout + result.stderr)
        self.assertIn("noGraph", result.stderr)
        self.assertEqual((self.tmp / "launches").read_text().splitlines(), ["launch"])
        rendered = [Path(entry["out"]).name for entry in json.loads((self.tmp / "batch.json").read_text())]
        self.assertEqual(rendered, ["withGraph.candidate.png"])
        ledger = {row["program"]: row["verdict"]
                  for row in json.loads((parity / "ledger.json").read_text())}
        self.assertEqual(ledger, {"withGraph": "PASS", "noGraph": "FAIL"})
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_compare_only_sweep_does_not_launch_nm_render(self):
        parity = self.tmp / "parity"
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        for helper in ("sweep.sh", "write-ledger.py", "make-batch-manifest.py"):
            shutil.copy2(REPO / "parity" / helper, parity / helper)
        (parity / "programs" / "chrome.dsl").write_text("noise().chrome().write(o0)\n")
        (parity / "out" / "chrome.golden.png").touch()
        runner = parity / "run.sh"
        runner.write_text(
            "#!/usr/bin/env bash\n"
            "printf '%s\\n' \"{\\\"name\\\":\\\"$1\\\",\\\"passed\\\":true,\\\"max_abs_diff\\\":0,\\\"mean_abs_diff\\\":0,\\\"ssim\\\":1,\\\"tolerance\\\":$2,\\\"ssim_min\\\":$3}\" > \"$(dirname \"$0\")/out/$1.report.json\"\n"
            "echo '[PASS] compare-only candidate'\n"
        )
        runner.chmod(0o755)

        result = subprocess.run(
            [shell_bash(), shell_path(parity / "sweep.sh")],
            env={**os.environ, "NM_RENDER": "/bin/false", "SKIP_RENDER": "1", "SKIP_GOLDEN": "1"},
            capture_output=True,
            text=True,
        )

        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        ledger = json.loads((parity / "ledger.json").read_text())
        self.assertEqual(ledger[0]["verdict"], "PASS")

    def test_sweep_applies_the_apple_m2_policies_only_on_an_apple_m2(self):
        # GAP-058: the Apple M2 NEAR policies (tol_for_apple_m2) apply on an
        # Apple M2; the Apple M4 and Linux llvmpipe keep their earlier bars for
        # those fixtures, and fixtures outside that table keep their tol_for()
        # policy everywhere.
        earlier = {"stipple": "2.001 0.98", "plasticWrapGloss": "27.001 0.999", "newton": "255 0.98"}
        expected = {
            ("Darwin", "Apple M2"): {"stipple": "248.001 0.997", "plasticWrapGloss": "39.001 0.999", "newton": "255 0.98"},
            ("Darwin", "Apple M2 Pro"): {"stipple": "248.001 0.997", "plasticWrapGloss": "39.001 0.999", "newton": "255 0.98"},
            ("Darwin", "Apple M4"): earlier,
            ("Linux", "Apple M2"): earlier,
        }
        for (host, chip), policies in expected.items():
            with self.subTest(host=host, chip=chip):
                root = self.tmp / f"{host}-{chip.replace(' ', '-')}"
                parity = root / "parity"
                (parity / "programs").mkdir(parents=True)
                (parity / "out").mkdir()
                for helper in ("sweep.sh", "write-ledger.py", "make-batch-manifest.py"):
                    shutil.copy2(REPO / "parity" / helper, parity / helper)
                for name in policies:
                    (parity / "programs" / f"{name}.dsl").write_text("noise().write(o0)\n")
                    (parity / "out" / f"{name}.golden.png").touch()
                (parity / "run.sh").write_text(
                    "#!/usr/bin/env bash\n"
                    "echo \"$1 $2 $3\" >> \"$(dirname \"$0\")/policies.txt\"\n"
                    "printf '%s\\n' \"{\\\"name\\\":\\\"$1\\\",\\\"passed\\\":true,\\\"max_abs_diff\\\":0,\\\"mean_abs_diff\\\":0,\\\"ssim\\\":1,\\\"tolerance\\\":$2,\\\"ssim_min\\\":$3}\" > \"$(dirname \"$0\")/out/$1.report.json\"\n"
                    "echo \"[PASS] $1\"\n"
                )
                (parity / "run.sh").chmod(0o755)
                (root / "bin").mkdir()
                (root / "bin" / "uname").write_text(f"#!/bin/sh\necho {host}\n")
                (root / "bin" / "uname").chmod(0o755)
                (root / "bin" / "sysctl").write_text(f"#!/bin/sh\necho '{chip}'\n")
                (root / "bin" / "sysctl").chmod(0o755)
                result = subprocess.run(
                    [shell_bash(), shell_path(parity / "sweep.sh")],
                    env={**os.environ, "PATH": f"{root / 'bin'}{os.pathsep}{os.environ['PATH']}", "NM_RENDER": "/bin/false",
                         "SKIP_RENDER": "1", "SKIP_GOLDEN": "1", "LEDGER_PATH": str(root / "ledger.json")},
                    capture_output=True, text=True,
                )
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                recorded = dict(line.split(" ", 1) for line in (parity / "policies.txt").read_text().splitlines())
                self.assertEqual(recorded, policies)

    def test_sweep_rejects_normal_child_nonzero_even_with_pass_report(self):
        parity = self.tmp / "parity"
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        for helper in ("sweep.sh", "write-ledger.py", "make-batch-manifest.py"):
            shutil.copy2(REPO / "parity" / helper, parity / helper)
        (parity / "programs" / "chrome.dsl").write_text("noise().chrome().write(o0)\n")
        (parity / "out" / "chrome.golden.png").touch()
        runner = parity / "run.sh"
        runner.write_text(
            "#!/usr/bin/env bash\n"
            "printf '%s\\n' '{\"name\":\"chrome\",\"passed\":true,\"max_abs_diff\":0,\"mean_abs_diff\":0,\"ssim\":1,\"tolerance\":32.001,\"ssim_min\":0.999}' > \"$(dirname \"$0\")/out/chrome.report.json\"\n"
            "echo '[PASS] chrome: forged status line'\n"
            "exit 7\n"
        )
        runner.chmod(0o755)

        result = subprocess.run(
            [shell_bash(), shell_path(parity / "sweep.sh")],
            env={**os.environ, "NM_RENDER": "/bin/false", "SKIP_RENDER": "1", "SKIP_GOLDEN": "1"},
            capture_output=True,
            text=True,
        )

        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(json.loads((parity / "ledger.json").read_text())[0]["verdict"], "FAIL")

    def test_sweep_rejects_timed_child_nonzero_even_with_pass_summary(self):
        parity = self.tmp / "parity"
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        for helper in ("sweep.sh", "write-ledger.py", "make-batch-manifest.py"):
            shutil.copy2(REPO / "parity" / helper, parity / helper)
        name = "temporalAberration"
        (parity / "programs" / f"{name}.dsl").write_text(
            "noise().temporalAberration().write(o0)\n"
        )
        for second in (10, 20, 30):
            (parity / "out" / f"{name}.golden.t{second}.png").touch()
            (parity / "out" / f"{name}.candidate.t{second}.png").touch()
            (parity / "out" / f"{name}.report.t{second}.json").write_text(json.dumps({
                "name": f"{name}_t{second}",
                "passed": True,
                "max_abs_diff": 1,
                "mean_abs_diff": 0.1,
                "ssim": 0.9999,
                "tolerance": 2.001,
                "ssim_min": 0.98,
            }))
        runner = parity / "run_samples.sh"
        runner.write_text(
            "#!/usr/bin/env bash\n"
            "echo '=== SAMPLES: temporalAberration 3/3 pass (tol=2.001 ssim>=0.98) ==='\n"
            "exit 7\n"
        )
        runner.chmod(0o755)

        result = subprocess.run(
            [shell_bash(), shell_path(parity / "sweep.sh")],
            env={**os.environ, "NM_RENDER": "/bin/false", "SKIP_RENDER": "1", "SKIP_GOLDEN": "1"},
            capture_output=True,
            text=True,
        )

        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(json.loads((parity / "ledger.json").read_text())[0]["verdict"], "FAIL")

    def _run_with_fake_renderer(self, renderer_exit):
        parity = self.tmp / "parity"
        (parity / "out").mkdir(parents=True)
        (parity / ".venv" / "bin").mkdir(parents=True)
        shutil.copy2(REPO / "parity" / "run.sh", parity / "run.sh")
        for suffix in ("graph.json", "golden.png", "candidate.png"):
            (parity / "out" / f"chrome.{suffix}").touch()
        (parity / "compare.py").write_text("# comparator stub\n")
        python = parity / ".venv" / "bin" / "python"
        python.write_text(
            "#!/usr/bin/env bash\n"
            "if [ -f \"$3\" ]; then echo '[PASS] stale candidate'; exit 0; fi\n"
            "echo '[FAIL] candidate missing'; exit 1\n"
        )
        python.chmod(0o755)
        renderer = self.tmp / "fake-nm-render"
        renderer.write_text(f"#!/usr/bin/env bash\nexit {renderer_exit}\n")
        renderer.chmod(0o755)

        return subprocess.run(
            [shell_bash(), shell_path(parity / "run.sh"), "chrome", "0", "0.999"],
            env={**os.environ, "NM_RENDER": shell_path(renderer)},
            capture_output=True,
            text=True,
        )

    def test_runner_rejects_stale_candidate_when_renderer_fails(self):
        result = self._run_with_fake_renderer(1)
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_runner_requires_renderer_to_create_a_new_candidate(self):
        result = self._run_with_fake_renderer(0)
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("no candidate", (result.stdout + result.stderr).lower())

    def _run_samples_with_fake_renderer(self, renderer_body, stale_candidates=False, compare_body=None):
        parity = self.tmp / "parity"
        (parity / "out").mkdir(parents=True)
        (parity / ".venv" / "bin").mkdir(parents=True)
        shutil.copy2(REPO / "parity" / "run_samples.sh", parity / "run_samples.sh")
        (parity / "out" / "temporalAberration.graph.json").write_text("{}")
        for second in (10, 20, 30):
            (parity / "out" / f"temporalAberration.golden.t{second}.png").touch()
            if stale_candidates:
                (parity / "out" / f"temporalAberration.candidate.t{second}.png").touch()
        (parity / "compare.py").write_text("# comparator stub\n")
        python = parity / ".venv" / "bin" / "python"
        python.write_text(
            "#!/usr/bin/env bash\n"
            + (compare_body or "echo '[PASS] synthetic timed sample'\n")
        )
        python.chmod(0o755)
        renderer = self.tmp / "fake-nm-render-samples"
        renderer.write_text("#!/usr/bin/env bash\n" + renderer_body)
        renderer.chmod(0o755)

        return subprocess.run(
            [shell_bash(), shell_path(parity / "run_samples.sh"), "temporalAberration", "2.001", "0.98", "30", "10", "256"],
            env={**os.environ, "NM_RENDER": shell_path(renderer)},
            capture_output=True,
            text=True,
        )

    def test_timed_runner_rejects_stale_samples_when_renderer_fails(self):
        result = self._run_samples_with_fake_renderer("exit 1\n", stale_candidates=True)
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_timed_runner_requires_every_expected_sample(self):
        candidate = self.tmp / "parity" / "out" / "temporalAberration.candidate.t10.png"
        result = self._run_samples_with_fake_renderer(
            f"touch '{shell_path(candidate)}'\nexit 0\n"
        )
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("1/3 pass", result.stdout)

    def test_timed_runner_does_not_count_pass_text_from_failing_comparator(self):
        out = self.tmp / "parity" / "out"
        renderer = ""
        for second in (10, 20, 30):
            renderer += f"touch '{shell_path(out / f'temporalAberration.candidate.t{second}.png')}'\n"
        result = self._run_samples_with_fake_renderer(
            renderer,
            compare_body="echo '[PASS] forged comparator line'\nexit 7\n",
        )

        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("0/3 pass", result.stdout)

    def _mint_with_fake_reference(self, script, programs, meshes=None, playwright=False, env=None, extra_args=(),
                                  chunk_size=1):
        parity = self.tmp / "parity"
        tools = self.tmp / "tools"
        reference = self.tmp / "reference"
        parity.mkdir()
        tools.mkdir()
        shutil.copy2(REPO / "parity" / script, parity / script)
        shutil.copy2(REPO / "tools" / "export-graph.mjs", tools / "export-graph.mjs")
        (reference / "shaders" / "effects").mkdir(parents=True)
        (reference / "shaders" / "src").mkdir()
        (reference / "shaders" / "src" / "index.js").write_text(FAKE_REFERENCE_COMPILER)
        (reference / "vendor" / "shade-mcp" / "harness").mkdir(parents=True)
        (reference / "vendor" / "shade-mcp" / "harness" / "index.js").write_text(FAKE_SHADE_HARNESS)
        (reference / "package.json").write_text('{"type": "module"}\n')
        if playwright:
            (reference / "node_modules" / "playwright").mkdir(parents=True)
            (reference / "node_modules" / "playwright" / "index.mjs").write_text(
                "export const chromium = { async launch (options) { return { args: options.args } } }\n"
            )
        paths = []
        for name, source in programs.items():
            path = parity / f"{name}.dsl"
            path.write_text(source)
            paths.append(str(path))
        for name, obj_text in (meshes or {}).items():
            (parity / f"{name}.obj").write_text(obj_text)
        out = self.tmp / "out"
        if script == "batch-golden.mjs":
            command = ["node", str(parity / script), str(out), "--size", "8", "--chunk-size", str(chunk_size), "--"] + paths
        else:
            command = ["node", str(parity / script), paths[0], str(out), "--size", "8", *extra_args]
        result = subprocess.run(
            command,
            env={**os.environ, "NM_REFERENCE_ROOT": str(reference), **(env or {})},
            capture_output=True,
            text=True,
            timeout=120,
        )
        return result, out

    def test_golden_chromium_args_reach_every_harness_launch(self):
        extra = {"NM_GOLDEN_CHROMIUM_ARGS": " --use-gl=angle  --use-angle=gl "}
        for script, programs in (
            ("export-and-render.mjs", {"single": "fill 0 255 0\n"}),
            ("batch-golden.mjs", {"first": "fill 0 255 0\n", "second": "fill 0 0 255\n"}),
        ):
            with self.subTest(script=script):
                result, _ = self._mint_with_fake_reference(script, programs, playwright=True, env=extra)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                lines = [l for l in result.stderr.splitlines() if "golden WebGL renderer" in l]
                self.assertEqual(len(lines), len(programs) if script == "batch-golden.mjs" else 1, result.stderr)
                for line in lines:
                    self.assertTrue(line.endswith("fake renderer --harness-arg --use-gl=angle --use-angle=gl"), line)
                remove_fixture_tree(self.tmp)
                self.tmp.mkdir()

    def test_batch_golden_counts_fixtures_of_an_aborted_chunk_as_failed(self):
        result, out = self._mint_with_fake_reference(
            "batch-golden.mjs", {"first": "fill 0 255 0\n", "second": "fill 0 0 255\n"},
            env={"FAKE_HARNESS_SETUP_FAILS": "1"},
        )

        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("BATCH-GOLDEN: minted=0 failed=2 total=2", result.stdout)
        self.assertIn("FAILED: first second", result.stderr)

    def test_golden_chromium_args_fail_when_the_harness_bypasses_them(self):
        for script in ("export-and-render.mjs", "batch-golden.mjs"):
            with self.subTest(script=script):
                result, out = self._mint_with_fake_reference(
                    script, {"bypassed": "fill 0 255 0\n"}, playwright=True,
                    env={"NM_GOLDEN_CHROMIUM_ARGS": "--use-angle=gl", "FAKE_HARNESS_BYPASS_PLAYWRIGHT": "1"},
                )
                self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn("NM_GOLDEN_CHROMIUM_ARGS is set", result.stderr)
                self.assertFalse((out / "bypassed.golden.png").exists())
                remove_fixture_tree(self.tmp)
                self.tmp.mkdir()

    def test_single_golden_mint_captures_the_loaded_program_after_a_slow_compile(self):
        result, out = self._mint_with_fake_reference(
            "export-and-render.mjs", {"slowCompile": "fill 0 255 0\n"}
        )

        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(png_pixel(out / "slowCompile.golden.png", 3, 3), (0, 255, 0, 255))

    def test_batch_golden_mint_captures_each_loaded_program_after_a_slow_compile(self):
        result, out = self._mint_with_fake_reference(
            "batch-golden.mjs", {"first": "fill 0 255 0\n", "second": "fill 0 0 255\n"}
        )

        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(png_pixel(out / "first.golden.png", 3, 3), (0, 255, 0, 255))
        self.assertEqual(png_pixel(out / "second.golden.png", 3, 3), (0, 0, 255, 255))
        self.assertNotIn("WARNING", result.stderr)

    def test_batch_golden_mint_rebuilds_controls_for_a_same_structure_fixture(self):
        programs = {"first": "fn 0 0 255\n", "second": "fn 0 255 0\n"}
        result, out = self._mint_with_fake_reference("export-and-render.mjs", {"second": programs["second"]})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        single = png_pixel(out / "second.golden.png", 3, 3)
        self.assertEqual(single, (0, 255, 0, 255))
        remove_fixture_tree(self.tmp)
        self.tmp.mkdir()

        # One browser session for both fixtures, as the sweep's chunks share one.
        result, out = self._mint_with_fake_reference("batch-golden.mjs", programs, chunk_size=len(programs))

        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("(2 fixtures, session restart)", result.stderr)
        self.assertEqual(png_pixel(out / "first.golden.png", 3, 3), (0, 0, 255, 255))
        self.assertEqual(png_pixel(out / "second.golden.png", 3, 3), single)

    def test_golden_mints_fail_without_the_demo_program_state(self):
        for script in ("export-and-render.mjs", "batch-golden.mjs"):
            with self.subTest(script=script):
                result, out = self._mint_with_fake_reference(
                    script, {"unguarded": "fn 0 255 0\n"}, env={"FAKE_HARNESS_NO_PROGRAM_STATE": "1"},
                )
                self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn("no window.__noisemakerProgramState._structure", result.stderr)
                self.assertFalse((out / "unguarded.golden.png").exists())
                remove_fixture_tree(self.tmp)
                self.tmp.mkdir()

    def test_single_golden_mint_loads_the_sidecar_mesh(self):
        result, out = self._mint_with_fake_reference(
            "export-and-render.mjs", {"meshed": "mesh0\n"}, meshes={"meshed": "fill 0 255 0\n"}
        )

        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(png_pixel(out / "meshed.golden.png", 3, 3), (0, 255, 0, 255))

    def test_batch_golden_mint_resets_a_mesh_the_previous_fixture_loaded(self):
        result, out = self._mint_with_fake_reference(
            "batch-golden.mjs",
            {"meshed": "mesh0\n", "unmeshed": "mesh0 without a sidecar\n"},
            meshes={"meshed": "fill 0 0 255\n"},
        )

        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(png_pixel(out / "meshed.golden.png", 3, 3), (0, 0, 255, 255))
        self.assertEqual(png_pixel(out / "unmeshed.golden.png", 3, 3), (0, 0, 0, 255))

    def test_batch_manifest_passes_a_sidecar_mesh_only_when_present(self):
        parity = self.tmp / "parity"
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        manifest_builder = parity / "make-batch-manifest.py"
        shutil.copy2(REPO / "parity" / "make-batch-manifest.py", manifest_builder)
        for name in ("withMesh", "noMesh"):
            (parity / "programs" / f"{name}.dsl").write_text("noise().meshRender().write(o0)\n")
            (parity / "out" / f"{name}.graph.json").write_text("{}")
        (parity / "programs" / "withMesh.obj").write_text("v 0 0 0\n")
        names_file = self.tmp / "names.txt"
        names_file.write_text("withMesh\nnoMesh\n")
        manifest_path = self.tmp / "batch.json"

        result = subprocess.run([
            "python3", str(manifest_builder), "--root", str(self.tmp),
            "--output", str(manifest_path), "--names-file", str(names_file),
        ], capture_output=True, text=True)

        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        entries = {Path(e["graph"]).name: e for e in json.loads(manifest_path.read_text())}
        self.assertEqual(entries["withMesh.graph.json"]["mesh"], str(parity / "programs" / "withMesh.obj"))
        self.assertNotIn("mesh", entries["noMesh.graph.json"])

    def test_runner_passes_a_sidecar_mesh_to_the_renderer(self):
        parity = self.tmp / "parity"
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        (parity / ".venv" / "bin").mkdir(parents=True)
        shutil.copy2(REPO / "parity" / "run.sh", parity / "run.sh")
        for suffix in ("graph.json", "golden.png"):
            (parity / "out" / f"meshy.{suffix}").touch()
        (parity / "programs" / "meshy.obj").write_text("v 0 0 0\n")
        (parity / "compare.py").write_text("# comparator stub\n")
        python = parity / ".venv" / "bin" / "python"
        python.write_text("#!/usr/bin/env bash\necho '[PASS] stub'\n")
        python.chmod(0o755)
        args_file = self.tmp / "renderer-args.txt"
        renderer = self.tmp / "fake-nm-render"
        renderer.write_text(
            "#!/usr/bin/env bash\n"
            f"printf '%s\\n' \"$@\" > '{shell_path(args_file)}'\n"
            "while [ $# -gt 0 ]; do [ \"$1\" = --out ] && touch \"$2\"; shift; done\n"
        )
        renderer.chmod(0o755)

        result = subprocess.run(
            [shell_bash(), shell_path(parity / "run.sh"), "meshy"],
            env={**os.environ, "NM_RENDER": shell_path(renderer)},
            capture_output=True,
            text=True,
        )

        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        args = args_file.read_text().splitlines()
        self.assertIn("--mesh", args)
        self.assertEqual(args[args.index("--mesh") + 1], shell_path(parity / "programs" / "meshy.obj"))

    def _run_with_venv_layout(self, interpreters):
        parity = self.tmp / "parity"
        (parity / "out").mkdir(parents=True)
        shutil.copy2(REPO / "parity" / "run.sh", parity / "run.sh")
        for suffix in ("graph.json", "golden.png"):
            (parity / "out" / f"chrome.{suffix}").touch()
        (parity / "compare.py").write_text("# comparator stub\n")
        for relative, verdict in interpreters.items():
            python = parity / ".venv" / relative
            python.parent.mkdir(parents=True, exist_ok=True)
            python.write_text(f"#!/usr/bin/env bash\necho '[{verdict}] {relative}'\n")
            python.chmod(0o755)
        renderer = self.tmp / "fake-nm-render"
        renderer.write_text(
            "#!/usr/bin/env bash\n"
            "while [ $# -gt 0 ]; do [ \"$1\" = --out ] && touch \"$2\"; shift; done\n"
        )
        renderer.chmod(0o755)
        return subprocess.run(
            [shell_bash(), shell_path(parity / "run.sh"), "chrome"],
            env={**os.environ, "NM_RENDER": shell_path(renderer)},
            capture_output=True,
            text=True,
        )

    def test_runner_uses_a_windows_venv_interpreter(self):
        result = self._run_with_venv_layout({"Scripts/python.exe": "PASS"})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("[PASS] Scripts/python.exe", result.stdout)

    def test_runner_prefers_the_posix_venv_interpreter(self):
        result = self._run_with_venv_layout({"bin/python": "PASS", "Scripts/python.exe": "FAIL"})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("[PASS] bin/python", result.stdout)


    def test_single_golden_mint_waits_for_the_host_overlay_regeneration(self):
        result, out = self._mint_with_fake_reference(
            "export-and-render.mjs", {"overlay": "fill 0 255 0 overlay 0 0 255\n"}
        )

        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(png_pixel(out / "overlay.golden.png", 3, 3), (0, 0, 255, 255))

    def test_single_golden_mint_exports_the_host_texture_it_sampled(self):
        result, out = self._mint_with_fake_reference(
            "export-and-render.mjs", {"hostText": "fill 0 255 0 text 255 255 0\n"}
        )

        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(png_pixel(out / "hostText.golden.png", 3, 3), (255, 255, 0, 255))
        self.assertEqual(png_pixel(out / "hostText.textTex_step_1.png", 7, 7), (255, 255, 0, 255))

    def test_batch_golden_mint_settles_host_inputs_and_drops_stale_textures(self):
        out = self.tmp / "out"
        out.mkdir()
        (out / "first.textTex_step_1.png").write_text("from an earlier mint")
        result, out = self._mint_with_fake_reference(
            "batch-golden.mjs",
            {"first": "fill 0 255 0 overlay 0 0 255\n", "second": "fill 0 0 0 text 255 0 255\n"},
        )

        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(png_pixel(out / "first.golden.png", 3, 3), (0, 0, 255, 255))
        self.assertFalse((out / "first.textTex_step_1.png").exists())
        self.assertEqual(png_pixel(out / "second.golden.png", 3, 3), (255, 0, 255, 255))
        self.assertEqual(png_pixel(out / "second.textTex_step_1.png", 7, 7), (255, 0, 255, 255))

    def test_golden_mints_export_the_asyncinit_overlay_they_sampled(self):
        result, out = self._mint_with_fake_reference(
            "export-and-render.mjs", {"overlay": "fill 0 255 0 overlay 0 0 255\n"}
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(png_pixel(out / "overlay.node_1_overlayTex.png", 7, 7), (0, 0, 255, 255))
        remove_fixture_tree(self.tmp)
        self.tmp.mkdir()

        out = self.tmp / "out"
        out.mkdir()
        (out / "second.node_1_overlayTex.png").write_text("from an earlier mint")
        result, out = self._mint_with_fake_reference(
            "batch-golden.mjs",
            {"first": "fill 0 255 0 overlay 255 0 0\n", "second": "fill 0 0 255\n"},
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(png_pixel(out / "first.node_1_overlayTex.png", 7, 7), (255, 0, 0, 255))
        self.assertFalse((out / "second.node_1_overlayTex.png").exists())

    def _runner_args_with_reference_overlays(self, env):
        parity = self.tmp / "parity"
        (parity / "out").mkdir(parents=True, exist_ok=True)
        (parity / ".venv" / "bin").mkdir(parents=True, exist_ok=True)
        shutil.copy2(REPO / "parity" / "run.sh", parity / "run.sh")
        for suffix in ("graph.json", "golden.png", "textTex_step_1.png", "node_1_overlayTex.png"):
            (parity / "out" / f"fibers.{suffix}").touch()
        (parity / "out" / "fibersSecond.node_1_overlayTex.png").touch()
        (parity / "compare.py").write_text("# comparator stub\n")
        python = parity / ".venv" / "bin" / "python"
        python.write_text("#!/usr/bin/env bash\necho '[PASS] synthetic'\n")
        python.chmod(0o755)
        args_file = self.tmp / "renderer-args.txt"
        renderer = self.tmp / "fake-nm-render-args"
        renderer.write_text(
            "#!/usr/bin/env bash\n"
            f"printf '%s\\n' \"$@\" > '{shell_path(args_file)}'\n"
            "while [ $# -gt 0 ]; do [ \"$1\" = --out ] && touch \"$2\"; shift; done\n"
        )
        renderer.chmod(0o755)
        result = subprocess.run(
            [shell_bash(), shell_path(parity / "run.sh"), "fibers"],
            env={**os.environ, "NM_RENDER": shell_path(renderer), **env},
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        args = args_file.read_text().splitlines()
        return [args[i + 1] for i, arg in enumerate(args) if arg == "--external-texture"], parity / "out"

    def test_runner_passes_reference_overlays_only_when_asked(self):
        textures, out = self._runner_args_with_reference_overlays({"NM_REFERENCE_OVERLAYS": "0"})
        self.assertEqual(textures, [f"textTex_step_1={shell_path(out / 'fibers.textTex_step_1.png')}"])

        textures, out = self._runner_args_with_reference_overlays({"NM_REFERENCE_OVERLAYS": "1"})
        self.assertEqual(textures, [
            f"textTex_step_1={shell_path(out / 'fibers.textTex_step_1.png')}",
            f"node_1_overlayTex={shell_path(out / 'fibers.node_1_overlayTex.png')}",
        ])

    def test_batch_manifest_passes_reference_overlays_only_when_asked(self):
        parity = self.tmp / "parity"
        (parity / "out").mkdir(parents=True)
        manifest_builder = parity / "make-batch-manifest.py"
        shutil.copy2(REPO / "parity" / "make-batch-manifest.py", manifest_builder)
        (parity / "out" / "fibers.graph.json").write_text("{}")
        (parity / "out" / "fibers.node_1_overlayTex.png").touch()
        (parity / "out" / "fibers.golden.png").touch()
        names_file = self.tmp / "names.txt"
        names_file.write_text("fibers\n")
        manifest_path = self.tmp / "batch.json"
        for flag, expected in (("0", None), ("1", {"node_1_overlayTex": str(parity / "out" / "fibers.node_1_overlayTex.png")})):
            with self.subTest(NM_REFERENCE_OVERLAYS=flag):
                result = subprocess.run([
                    "python3", str(manifest_builder), "--root", str(self.tmp),
                    "--output", str(manifest_path), "--names-file", str(names_file),
                ], env={**os.environ, "NM_REFERENCE_OVERLAYS": flag}, capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                entry = json.loads(manifest_path.read_text())[0]
                self.assertEqual(entry.get("externalTextures"), expected)

    def test_runner_passes_saved_host_textures_to_the_renderer(self):
        parity = self.tmp / "parity"
        (parity / "out").mkdir(parents=True)
        (parity / ".venv" / "bin").mkdir(parents=True)
        shutil.copy2(REPO / "parity" / "run.sh", parity / "run.sh")
        for suffix in ("graph.json", "golden.png", "textTex_step_1.png"):
            (parity / "out" / f"text.{suffix}").touch()
        (parity / "out" / "textSecond.textTex_step_1.png").touch()
        (parity / "compare.py").write_text("# comparator stub\n")
        python = parity / ".venv" / "bin" / "python"
        python.write_text("#!/usr/bin/env bash\necho '[PASS] synthetic'\n")
        python.chmod(0o755)
        args_file = self.tmp / "renderer-args.txt"
        renderer = self.tmp / "fake-nm-render-args"
        renderer.write_text(
            "#!/usr/bin/env bash\n"
            f"printf '%s\\n' \"$@\" > '{shell_path(args_file)}'\n"
            "while [ $# -gt 0 ]; do [ \"$1\" = --out ] && touch \"$2\"; shift; done\n"
        )
        renderer.chmod(0o755)

        result = subprocess.run(
            [shell_bash(), shell_path(parity / "run.sh"), "text"],
            env={**os.environ, "NM_RENDER": shell_path(renderer)},
            capture_output=True,
            text=True,
        )

        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        args = args_file.read_text().splitlines()
        texture = shell_path(parity / "out" / "text.textTex_step_1.png")
        self.assertEqual(args.count("--external-texture"), 1, args)
        self.assertEqual(args[args.index("--external-texture") + 1], f"textTex_step_1={texture}")


    def test_timed_golden_mint_starts_from_cleared_graph_state(self):
        result, out = self._mint_with_fake_reference(
            "export-and-render.mjs", {"solver": "fill 0 0 0 sim\n"},
            extra_args=("--run-seconds", "1", "--sample-every", "1"),
        )

        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        # 60 protocol frames from a cleared state; the demo's 22 paused
        # renders after the load must not carry into the series.
        self.assertEqual(png_pixel(out / "solver.golden.t1.png", 3, 3), (60, 0, 0, 255))

    def test_live_dsl_sweep_passes_saved_host_textures_to_the_renderer(self):
        parity = self.tmp / "parity"
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        for helper in ("sweep.sh", "write-ledger.py"):
            shutil.copy2(REPO / "parity" / helper, parity / helper)
        for name in ("text", "plain"):
            (parity / "programs" / f"{name}.dsl").write_text("noise().text().write(o0)\n")
            (parity / "out" / f"{name}.golden.png").touch()
            (parity / "out" / f"{name}.graph.json").write_text("{}")
        (parity / "out" / "text.textTex_step_1.png").touch()
        runner = parity / "run.sh"
        runner.write_text(
            "#!/usr/bin/env bash\n"
            "name=$1\n"
            "printf '%s\\n' \"{\\\"name\\\":\\\"$name\\\",\\\"passed\\\":true,\\\"max_abs_diff\\\":0,\\\"mean_abs_diff\\\":0,\\\"ssim\\\":1,\\\"tolerance\\\":$2,\\\"ssim_min\\\":$3}\" > \"$(dirname \"$0\")/out/$name.report.json\"\n"
            "echo \"[PASS] $name: synthetic live-DSL candidate\"\n"
        )
        runner.chmod(0o755)
        launches = self.tmp / "launches"
        renderer = self.tmp / "fake-nm-render"
        renderer.write_text(
            "#!/usr/bin/env bash\n"
            f"echo \"$*\" >> '{shell_path(launches)}'\n"
            "while [ $# -gt 0 ]; do [ \"$1\" = --out ] && touch \"$2\"; shift; done\n"
        )
        renderer.chmod(0o755)

        result = subprocess.run(
            [shell_bash(), shell_path(parity / "sweep.sh")],
            env={**os.environ, "NM_RENDER": shell_path(renderer), "SKIP_GOLDEN": "1", "NM_LIVE_DSL": "1"},
            capture_output=True,
            text=True,
        )

        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        lines = launches.read_text().splitlines()
        text_launch = [line for line in lines if "text.dsl" in line]
        plain_launch = [line for line in lines if "plain.dsl" in line]
        self.assertEqual(len(text_launch), 1, lines)
        self.assertEqual(len(plain_launch), 1, lines)
        texture = shell_path(parity / "out" / "text.textTex_step_1.png")
        self.assertIn(f"--external-texture textTex_step_1={texture}", text_launch[0])
        self.assertNotIn("--external-texture", plain_launch[0])


    def test_live_dsl_sweep_passes_reference_overlays_only_when_asked(self):
        for flag in ("0", "1"):
            with self.subTest(NM_REFERENCE_OVERLAYS=flag):
                parity = self.tmp / "parity"
                (parity / "programs").mkdir(parents=True)
                (parity / "out").mkdir()
                for helper in ("sweep.sh", "write-ledger.py"):
                    shutil.copy2(REPO / "parity" / helper, parity / helper)
                (parity / "programs" / "fibers.dsl").write_text("noise().fibers().write(o0)\n")
                (parity / "out" / "fibers.golden.png").touch()
                (parity / "out" / "fibers.graph.json").write_text("{}")
                (parity / "out" / "fibers.node_1_overlayTex.png").touch()
                runner = parity / "run.sh"
                runner.write_text(
                    "#!/usr/bin/env bash\n"
                    "name=$1\n"
                    "printf '%s\\n' \"{\\\"name\\\":\\\"$name\\\",\\\"passed\\\":true,\\\"max_abs_diff\\\":0,\\\"mean_abs_diff\\\":0,\\\"ssim\\\":1,\\\"tolerance\\\":$2,\\\"ssim_min\\\":$3}\" > \"$(dirname \"$0\")/out/$name.report.json\"\n"
                    "echo \"[PASS] $name: synthetic live-DSL candidate\"\n"
                )
                runner.chmod(0o755)
                launches = self.tmp / "launches"
                renderer = self.tmp / "fake-nm-render"
                renderer.write_text(
                    "#!/usr/bin/env bash\n"
                    f"echo \"$*\" >> '{shell_path(launches)}'\n"
                    "while [ $# -gt 0 ]; do [ \"$1\" = --out ] && touch \"$2\"; shift; done\n"
                )
                renderer.chmod(0o755)

                result = subprocess.run(
                    [shell_bash(), shell_path(parity / "sweep.sh")],
                    env={**os.environ, "NM_RENDER": shell_path(renderer), "SKIP_GOLDEN": "1", "NM_LIVE_DSL": "1",
                         "NM_REFERENCE_OVERLAYS": flag},
                    capture_output=True,
                    text=True,
                )

                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                lines = launches.read_text().splitlines()
                self.assertEqual(len(lines), 1, lines)
                overlay = f"--external-texture node_1_overlayTex={shell_path(parity / 'out' / 'fibers.node_1_overlayTex.png')}"
                if flag == "1":
                    self.assertIn(overlay, lines[0])
                else:
                    self.assertNotIn("--external-texture", lines[0])
                remove_fixture_tree(self.tmp)
                self.tmp.mkdir()

    def test_signal_sidecar_fixtures_are_forwarded_by_manifest_runner_and_live_dsl(self):
        parity = self.tmp / "parity"
        (parity / "programs").mkdir(parents=True)
        (parity / "out").mkdir()
        (parity / ".venv" / "bin").mkdir(parents=True)
        for helper in ("make-batch-manifest.py", "run.sh", "sweep.sh", "write-ledger.py"):
            shutil.copy2(REPO / "parity" / helper, parity / helper)
        (parity / "programs" / "scope.dsl").write_text("search synth\nscope().write(o0)\nrender(o0)\n")
        (parity / "programs" / "scope.audio.json").write_text('{"waveform":[0.5],"spectrum":[0.5]}\n')
        (parity / "programs" / "roll.dsl").write_text("search synth\nroll().write(o0)\nrender(o0)\n")
        (parity / "programs" / "roll.midi.json").write_text('{"clockCount":12,"notes":[{"channel":1,"key":60,"velocity":100}]}\n')
        for name in ("scope", "roll"):
            (parity / "out" / f"{name}.graph.json").write_text("{}")
            (parity / "out" / f"{name}.golden.png").touch()

        names_file = self.tmp / "names.txt"
        names_file.write_text("scope\nroll\n")
        manifest_path = self.tmp / "batch.json"
        res = subprocess.run([
            "python3", str(parity / "make-batch-manifest.py"), "--root", str(self.tmp),
            "--output", str(manifest_path), "--names-file", str(names_file),
        ], capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        entries = {Path(e["out"]).name: e for e in json.loads(manifest_path.read_text())}
        self.assertEqual(entries["scope.candidate.png"].get("audioState"), str(parity / "programs" / "scope.audio.json"))
        self.assertNotIn("midiState", entries["scope.candidate.png"])
        self.assertEqual(entries["roll.candidate.png"].get("midiState"), str(parity / "programs" / "roll.midi.json"))
        self.assertNotIn("audioState", entries["roll.candidate.png"])

        (parity / "compare.py").write_text("# comparator stub\n")
        python = parity / ".venv" / "bin" / "python"
        python.write_text("#!/usr/bin/env bash\necho '[PASS] synthetic'\n")
        python.chmod(0o755)
        args_file = self.tmp / "runner-args.txt"
        renderer = self.tmp / "fake-nm-render-signals"
        renderer.write_text(
            "#!/usr/bin/env bash\n"
            f"printf '%s\\n' \"$@\" > '{shell_path(args_file)}'\n"
            "while [ $# -gt 0 ]; do [ \"$1\" = --out ] && touch \"$2\"; shift; done\n"
        )
        renderer.chmod(0o755)
        run_res = subprocess.run(
            [shell_bash(), shell_path(parity / "run.sh"), "scope"],
            env={**os.environ, "NM_RENDER": shell_path(renderer)},
            capture_output=True,
            text=True,
        )
        self.assertEqual(run_res.returncode, 0, run_res.stdout + run_res.stderr)
        args = args_file.read_text().splitlines()
        self.assertIn("--audio-state", args)
        self.assertEqual(args[args.index("--audio-state") + 1], shell_path(parity / "programs" / "scope.audio.json"))

        run_midi = subprocess.run(
            [shell_bash(), shell_path(parity / "run.sh"), "roll"],
            env={**os.environ, "NM_RENDER": shell_path(renderer)},
            capture_output=True,
            text=True,
        )
        self.assertEqual(run_midi.returncode, 0, run_midi.stdout + run_midi.stderr)
        midi_args = args_file.read_text().splitlines()
        self.assertIn("--midi-state", midi_args)
        self.assertEqual(midi_args[midi_args.index("--midi-state") + 1], shell_path(parity / "programs" / "roll.midi.json"))

        launches = self.tmp / "live-launches"
        live_runner = parity / "run.sh"
        live_runner.write_text(
            "#!/usr/bin/env bash\n"
            "name=$1\n"
            "printf '%s\\n' \"{\\\"name\\\":\\\"$name\\\",\\\"passed\\\":true,\\\"max_abs_diff\\\":0,\\\"mean_abs_diff\\\":0,\\\"ssim\\\":1,\\\"tolerance\\\":$2,\\\"ssim_min\\\":$3}\" > \"$(dirname \"$0\")/out/$name.report.json\"\n"
            "echo \"[PASS] $name: synthetic live-DSL candidate\"\n"
        )
        live_runner.chmod(0o755)
        live_renderer = self.tmp / "fake-nm-render-live-signals"
        live_renderer.write_text(
            "#!/usr/bin/env bash\n"
            f"echo \"$*\" >> '{shell_path(launches)}'\n"
            "while [ $# -gt 0 ]; do [ \"$1\" = --out ] && touch \"$2\"; shift; done\n"
        )
        live_renderer.chmod(0o755)
        sweep_res = subprocess.run(
            [shell_bash(), shell_path(parity / "sweep.sh")],
            env={**os.environ, "NM_RENDER": shell_path(live_renderer), "SKIP_GOLDEN": "1", "NM_LIVE_DSL": "1"},
            capture_output=True,
            text=True,
        )
        self.assertEqual(sweep_res.returncode, 0, sweep_res.stdout + sweep_res.stderr)
        lines = launches.read_text().splitlines()
        scope_line = [line for line in lines if "scope.dsl" in line]
        roll_line = [line for line in lines if "roll.dsl" in line]
        self.assertEqual(len(scope_line), 1, lines)
        self.assertEqual(len(roll_line), 1, lines)
        self.assertIn(f"--audio-state {shell_path(parity / 'programs' / 'scope.audio.json')}", scope_line[0])
        self.assertIn(f"--midi-state {shell_path(parity / 'programs' / 'roll.midi.json')}", roll_line[0])


if __name__ == "__main__":
    unittest.main()
