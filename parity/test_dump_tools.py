"""Regression tests for inheritsSeed forwarding in reference compiler dump tools."""
import json
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
TOOLS = REPO / 'tools'


class TestDumpToolsInheritsSeed(unittest.TestCase):
    def _make_ref(self, root):
        ref = root / 'ref'
        src = ref / 'shaders' / 'src'
        lang = src / 'lang'
        runtime = src / 'runtime'
        life_dir = ref / 'shaders' / 'effects' / 'points' / 'life'
        effects_json_dir = root / 'effects' / 'points'
        lang.mkdir(parents=True)
        runtime.mkdir(parents=True)
        life_dir.mkdir(parents=True)
        effects_json_dir.mkdir(parents=True)

        (ref / 'package.json').write_text('{"type":"module"}\n', encoding='utf-8')
        (lang / 'ops.js').write_text(
            'export const ops = {}\n'
            'export function registerOp(key, spec) { ops[key] = spec }\n',
            encoding='utf-8',
        )
        (lang / 'enums.js').write_text(
            'export const stdEnums = {}\n'
            'export async function mergeIntoEnums() { return {} }\n',
            encoding='utf-8',
        )
        (lang / 'effectAliases.js').write_text(
            'export function registerEffectAlias() {}\n',
            encoding='utf-8',
        )
        (lang / 'paramAliases.js').write_text(
            'export function registerParamAliases() {}\n',
            encoding='utf-8',
        )
        (runtime / 'registry.js').write_text(
            'const effects = new Map()\n'
            'export function registerEffect(k, v) { effects.set(k, v) }\n'
            'export function getAllEffects() { return effects }\n',
            encoding='utf-8',
        )
        (lang / 'lexer.js').write_text(
            'export function lex(src) { return src }\n',
            encoding='utf-8',
        )
        (lang / 'parser.js').write_text(
            'export function parse(tokens) { return { source: tokens } }\n',
            encoding='utf-8',
        )
        (lang / 'validator.js').write_text(
            'import { ops } from "./ops.js"\n'
            'export function registerStarterOps() {}\n'
            'export function validate(ast) {\n'
            '  const lifeArgs = ops["points.life"]?.args || []\n'
            '  const ms = lifeArgs.find(a => a.name === "matrixSeed")\n'
            '  const derived = ms?.inheritsSeed === true ? 935 : 42\n'
            '  return { seed: 1234, matrixSeed: derived, lifeArgs, source: ast.source }\n'
            '}\n',
            encoding='utf-8',
        )
        (runtime / 'expander.js').write_text(
            'export function expand(validated) {\n'
            '  return { seed: validated.seed, matrixSeed: validated.matrixSeed, lifeArgs: validated.lifeArgs }\n'
            '}\n',
            encoding='utf-8',
        )
        (src / 'index.js').write_text(
            'import { ops, registerOp } from "./lang/ops.js"\n'
            'import { stdEnums, mergeIntoEnums } from "./lang/enums.js"\n'
            'import { registerEffect } from "./runtime/registry.js"\n'
            'import { registerStarterOps } from "./lang/validator.js"\n'
            'export { registerOp, stdEnums, mergeIntoEnums, registerEffect, registerStarterOps }\n'
            'export function sanitizeEnumName(s) { return s }\n'
            'export function compileGraph(dsl) {\n'
            '  const lifeArgs = ops["points.life"]?.args || []\n'
            '  const ms = lifeArgs.find(a => a.name === "matrixSeed")\n'
            '  const derived = ms?.inheritsSeed === true ? 935 : 42\n'
            '  return {\n'
            '    id: "probe", source: dsl, seed: 1234, renderSurface: "o0",\n'
            '    passes: [{\n'
            '      id: "node_0_pass_0", effectNamespace: "points", effectFunc: "life",\n'
            '      program: "node_0_matrix", inputs: {}, outputs: { fragColor: "outputTex" },\n'
            '      uniforms: { matrixSeed: derived }, uniformSpecs: {}\n'
            '    }],\n'
            '    allocations: {}, textures: new Map(), programs: {}\n'
            '  }\n'
            '}\n',
            encoding='utf-8',
        )
        life_def = {
            'name': 'Life',
            'namespace': 'points',
            'func': 'life',
            'globals': {
                'matrixSeed': {
                    'type': 'int',
                    'default': 42,
                    'uniform': 'matrixSeed',
                    'min': 0,
                    'max': 1000,
                    'inheritsSeed': True,
                },
                'typeCount': {
                    'type': 'int',
                    'default': 6,
                    'uniform': 'typeCount',
                    'min': 2,
                    'max': 8,
                },
            },
            'passes': [
                {'name': 'matrix', 'program': 'matrix', 'inputs': {}, 'outputs': {'fragColor': 'forceMatrix'}},
            ],
        }
        (life_dir / 'definition.js').write_text(
            f'export default {json.dumps(life_def)}\n',
            encoding='utf-8',
        )
        (effects_json_dir / 'life.json').write_text(json.dumps(life_def), encoding='utf-8')
        dsl_file = root / 'probe.dsl'
        dsl_file.write_text('search points\nseed 1234\nlife().write(o0)\nrender(o0)\n', encoding='utf-8')
        return ref, root / 'effects', dsl_file

    def test_all_five_reference_dump_tools_forward_inherits_seed(self):
        with tempfile.TemporaryDirectory() as tmp:
            ref, effects_dir, dsl_file = self._make_ref(Path(tmp))
            env = {**os.environ, 'NM_REFERENCE_ROOT': str(ref)}

            with self.subTest(tool='dump-registry.mjs'):
                res = subprocess.run(
                    ['node', str(TOOLS / 'dump-registry.mjs'), str(effects_dir)],
                    cwd=str(REPO), env=env, capture_output=True, text=True,
                )
                self.assertEqual(res.returncode, 0, res.stderr)
                data = json.loads(res.stdout)
                args = data['ops']['points.life']['args']
                ms = next(a for a in args if a['name'] == 'matrixSeed')
                tc = next(a for a in args if a['name'] == 'typeCount')
                self.assertTrue(ms.get('inheritsSeed') is True, f'matrixSeed arg missing inheritsSeed: {ms}')
                self.assertNotIn('inheritsSeed', tc)

            with self.subTest(tool='dump-validate.mjs'):
                res = subprocess.run(
                    ['node', str(TOOLS / 'dump-validate.mjs'), str(effects_dir), str(dsl_file)],
                    cwd=str(REPO), env=env, capture_output=True, text=True,
                )
                self.assertEqual(res.returncode, 0, res.stderr)
                entry = json.loads(res.stdout)[str(dsl_file)]
                self.assertTrue(entry['ok'], entry)
                self.assertEqual(entry['out']['matrixSeed'], 935)

            with self.subTest(tool='dump-expand.mjs'):
                res = subprocess.run(
                    ['node', str(TOOLS / 'dump-expand.mjs'), str(effects_dir), str(dsl_file)],
                    cwd=str(REPO), env=env, capture_output=True, text=True,
                )
                self.assertEqual(res.returncode, 0, res.stderr)
                entry = json.loads(res.stdout)[str(dsl_file)]
                self.assertTrue(entry['ok'], entry)
                self.assertEqual(entry['out']['matrixSeed'], 935)

            with self.subTest(tool='dump-graph.mjs'):
                res = subprocess.run(
                    ['node', str(TOOLS / 'dump-graph.mjs'), str(effects_dir), str(dsl_file)],
                    cwd=str(REPO), env=env, capture_output=True, text=True,
                )
                self.assertEqual(res.returncode, 0, res.stderr)
                entry = json.loads(res.stdout)[str(dsl_file)]
                self.assertTrue(entry['ok'], entry)
                self.assertEqual(entry['out']['passes'][0]['uniforms']['matrixSeed'], 935)

            with self.subTest(tool='export-graph.mjs'):
                res = subprocess.run(
                    ['node', str(TOOLS / 'export-graph.mjs'), '--file', str(dsl_file)],
                    cwd=str(REPO), env=env, capture_output=True, text=True,
                )
                self.assertEqual(res.returncode, 0, res.stderr)
                graph = json.loads(res.stdout)
                self.assertEqual(graph['passes'][0]['uniforms']['matrixSeed'], 935)


if __name__ == '__main__':
    unittest.main()
