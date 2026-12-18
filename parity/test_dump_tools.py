"""Regression tests for inheritsSeed forwarding in the reference dump tools.

Every check here runs the real reference engine at NM_REFERENCE_ROOT against
the converted definitions this repository ships, so the expected value is the
reference compiler's own output, never a constant written into the test.

The issue under test: `shaders/src/renderer/canvas.js` registers each op
argument with `inheritsSeed: true` forwarded, so `shaders/src/lang/validator.js`
treats an `inheritsSeed: true` parameter as a program-seed target. The offline
tools in `tools/` mirror that registration and must forward the flag too.

The oracle below registers effects straight from the reference
`shaders/effects/<ns>/<name>/definition.js` files and calls the reference
`compileGraph`. It shares no code with the tools it checks.

The reference checkout comes from NM_REFERENCE_ROOT, else from the pinned
checkout scripts/test resolves into the temp directory. Set NM_REFERENCE_ROOT
when running these tests outside scripts/test.
"""
import json
import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
EFFECTS = REPO / 'qt' / 'noisemaker' / 'effects'
PROGRAM = (
    'search synth, points, render\n'
    'seed 1234\n'
    'noise().pointsEmit().life().pointsRender().write(o0)\n'
    'render(o0)\n'
)

ORACLE = r"""
import { readdirSync, statSync } from 'node:fs'
import { pathToFileURL } from 'node:url'
const REF = process.env.NM_REFERENCE_ROOT
const load = async path => import(pathToFileURL(path).href)
const { compileGraph, registerOp, registerEffect, registerStarterOps } =
  await load(`${REF}/shaders/src/index.js`)
const { registerEffectAlias } = await load(`${REF}/shaders/src/lang/effectAliases.js`)
const { registerParamAliases } = await load(`${REF}/shaders/src/lang/paramAliases.js`)

function walk(dir, out = []) {
  for (const entry of readdirSync(dir)) {
    const path = `${dir}/${entry}`
    if (statSync(path).isDirectory()) walk(path, out)
    else if (entry === 'definition.js') out.push(path)
  }
  return out
}

const SENT = ['inputTex', 'inputTex3d', 'src', 'o0', 'o1']
for (const path of walk(`${REF}/shaders/effects`).sort()) {
  const inst = (await load(path)).default
  const { namespace, func } = inst
  const args = Object.entries(inst.globals || {}).map(([key, spec]) => ({
    name: key,
    type: spec.type === 'vec4' ? 'color' : spec.type,
    default: spec.default,
    enum: spec.enum || spec.enumPath,
    enumPath: spec.enum || spec.enumPath,
    min: spec.min,
    max: spec.max,
    uniform: spec.uniform,
    choices: spec.choices,
    ...(spec.inheritsSeed && { inheritsSeed: true })
  }))
  registerOp(`${namespace}.${func}`, { name: func, args })
  registerEffect(`${namespace}.${func}`, inst)
  if (inst.deprecatedBy) registerEffectAlias(`${namespace}.${func}`, inst.deprecatedBy)
  if (inst.paramAliases) registerParamAliases(`${namespace}.${func}`, inst.paramAliases)
  const starter = !((inst.passes || []).some(
    pass => pass.inputs && Object.values(pass.inputs).some(value => SENT.includes(value))))
  if (starter) registerStarterOps([func])
}

const graph = compileGraph(process.argv[2])
const life = (graph.passes || [])
  .filter(pass => (pass.effectKey || '') === 'points.life')
  .map(pass => ({ id: pass.id, matrixSeed: pass.uniforms && pass.uniforms.matrixSeed }))
process.stdout.write(JSON.stringify({ life }))
"""


def reference_root():
    root = os.environ.get('NM_REFERENCE_ROOT') or os.environ.get('NM_TEST_REFERENCE')
    if root:
        return Path(root)
    # scripts/test resolves the pinned reference checkout into the temp
    # directory; resolve the same path here so the unit-test step, which runs
    # without NM_REFERENCE_ROOT, finds that checkout.
    root = Path(os.environ.get('TMPDIR') or tempfile.gettempdir()) \
        / f'noisemaker-reference-{pinned_revision()[:12]}'
    if not (root / 'shaders' / 'src').is_dir():
        raise RuntimeError(f'no reference checkout at {root}; set NM_REFERENCE_ROOT')
    return root


def reference_head(root):
    res = subprocess.run(['git', '-C', str(root), 'rev-parse', '--verify', 'HEAD^{commit}'],
                         capture_output=True, text=True)
    return res.stdout.strip() if res.returncode == 0 else None


def pinned_revision():
    text = (REPO / 'scripts' / 'test').read_text(encoding='utf-8')
    match = re.search(r"const PIN = '([0-9a-f]{40})'", text)
    if not match:
        raise RuntimeError('scripts/test does not declare a PIN revision')
    return match.group(1)


class TestDumpToolsInheritsSeed(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.ref = reference_root()
        head = reference_head(cls.ref)
        cls.pin = pinned_revision()
        if head is not None and head != cls.pin:
            raise RuntimeError(f'reference checkout at {head}, not the pinned {cls.pin}')
        cls.tmp = tempfile.TemporaryDirectory()
        root = Path(cls.tmp.name)
        cls.dsl = root / 'life.dsl'
        cls.dsl.write_text(PROGRAM, encoding='utf-8')
        oracle = root / 'oracle.mjs'
        oracle.write_text(ORACLE, encoding='utf-8')
        cls.env = {**os.environ, 'NM_REFERENCE_ROOT': str(cls.ref)}
        cls.oracle = json.loads(cls.run_node([str(oracle), PROGRAM]).stdout)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    @classmethod
    def run_node(cls, args):
        res = subprocess.run(['node', *args], cwd=str(REPO), env=cls.env,
                             capture_output=True, text=True)
        if res.returncode != 0:
            raise AssertionError(f'node {" ".join(args)} exit {res.returncode}: {res.stderr}')
        return res

    def oracle_seeds(self):
        return [entry['matrixSeed'] for entry in self.oracle['life']]

    def test_reference_compile_graph_inherits_the_program_seed(self):
        seeds = self.oracle_seeds()
        self.assertTrue(seeds, 'reference compileGraph produced no points.life passes')
        self.assertEqual(set(seeds), {935}, f'reference matrixSeed draws: {seeds}')

    def test_export_graph_matches_reference_compile_graph(self):
        res = self.run_node(['tools/export-graph.mjs', '--file', str(self.dsl)])
        graph = json.loads(res.stdout)
        seeds = [pass_obj['uniforms']['matrixSeed'] for pass_obj in graph['passes']
                 if pass_obj.get('effectKey') == 'points.life']
        self.assertEqual(seeds, self.oracle_seeds())

    def test_dump_validate_matches_reference_compile_graph(self):
        res = self.run_node(['tools/dump-validate.mjs', str(EFFECTS), str(self.dsl)])
        entry = json.loads(res.stdout)[str(self.dsl)]
        self.assertTrue(entry['ok'], entry)
        chain = entry['out']['plans'][0]['chain']
        life = next(step for step in chain if step['op'] == 'points.life')
        self.assertEqual(life['args']['matrixSeed'], self.oracle_seeds()[0])
        self.assertEqual(life['inheritedSeeds'], {'matrixSeed': True})

    def test_dump_expand_matches_reference_compile_graph(self):
        res = self.run_node(['tools/dump-expand.mjs', str(EFFECTS), str(self.dsl)])
        entry = json.loads(res.stdout)[str(self.dsl)]
        self.assertTrue(entry['ok'], entry)
        seeds = [pass_obj['uniforms']['matrixSeed'] for pass_obj in entry['out']['passes']
                 if pass_obj.get('effectKey') == 'points.life']
        self.assertEqual(seeds, self.oracle_seeds())

    def test_dump_graph_matches_reference_compile_graph(self):
        res = self.run_node(['tools/dump-graph.mjs', str(EFFECTS), str(self.dsl)])
        entry = json.loads(res.stdout)[str(self.dsl)]
        self.assertTrue(entry['ok'], entry)
        seeds = [pass_obj['uniforms']['matrixSeed'] for pass_obj in entry['out']['passes']
                 if pass_obj.get('effectKey') == 'points.life']
        self.assertEqual(seeds, self.oracle_seeds())

    def test_dump_registry_carries_inherits_seed(self):
        res = self.run_node(['tools/dump-registry.mjs', str(EFFECTS)])
        args = json.loads(res.stdout)['ops']['points.life']['args']
        matrix_seed = next(arg for arg in args if arg['name'] == 'matrixSeed')
        type_count = next(arg for arg in args if arg['name'] == 'typeCount')
        self.assertIs(matrix_seed.get('inheritsSeed'), True)
        self.assertNotIn('inheritsSeed', type_count)


if __name__ == '__main__':
    unittest.main()
