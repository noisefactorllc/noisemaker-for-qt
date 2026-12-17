"""Regression tests for converter CLI flag validation, atomic writes, and compute-pass projection."""

import json
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
CONVERT_DEFS = REPO / 'tools' / 'convert-definitions.mjs'
CONVERT_UI = REPO / 'tools' / 'convert-effects-ui.mjs'
CONVERT_SHADERS = REPO / 'tools' / 'convert-shaders-qt.mjs'


class ConverterCliTests(unittest.TestCase):
    def _make_minimal_ref(self, root):
        ref_root = root / 'ref'
        effects_dir = ref_root / 'shaders' / 'effects'
        good_dir = effects_dir / 'synth' / 'aaaGood'
        glsl_dir = good_dir / 'glsl'
        glsl_dir.mkdir(parents=True)
        (good_dir / 'definition.js').write_text(
            'export default class AaaGood {\n'
            '  name = "AaaGood"\n'
            '  namespace = "synth"\n'
            '  func = "aaaGood"\n'
            '  globals = {}\n'
            '  passes = [{ name: "main", program: "main", inputs: {}, outputs: { fragColor: "outputTex" } }]\n'
            '  textures = {}\n'
            '}\n',
            encoding='utf-8',
        )
        (glsl_dir / 'main.glsl').write_text(
            '#version 300 es\nprecision highp float;\nout vec4 fragColor;\nvoid main(){ fragColor = vec4(1.0); }\n',
            encoding='utf-8',
        )
        (effects_dir / 'manifest.json').write_text(
            json.dumps({'synth/aaaGood': {'starter': True}}),
            encoding='utf-8',
        )
        (effects_dir / 'strings.en.json').write_text('{}\n', encoding='utf-8')
        return ref_root

    def test_unknown_flags_reject_without_mutating_output_dir(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            ref_root = self._make_minimal_ref(root)

            for tool, flags in (
                (CONVERT_DEFS, (['--help'], ['-h'], ['--bogus'], ['synth/a', 'synth/b'])),
                (CONVERT_UI, (['--help'], ['-h'], ['--bogus'], ['synth/a', 'synth/b'])),
                (CONVERT_SHADERS, (['--help'], ['-h'], ['--bogus'], ['synth/a'])),
            ):
                for argv in flags:
                    with self.subTest(tool=tool.name, argv=argv):
                        out_dir = root / f'out_{tool.stem}_{abs(hash(tuple(argv)))}'
                        out_dir.mkdir(parents=True)
                        sentinel = out_dir / 'sentinel.txt'
                        sentinel.write_text('keep\n', encoding='utf-8')
                        env = {
                            **os.environ,
                            'NM_REFERENCE_ROOT': str(ref_root),
                            'NM_OUT_DIR': str(out_dir),
                        }
                        res = subprocess.run(
                            ['node', str(tool), *argv],
                            cwd=str(REPO),
                            env=env,
                            capture_output=True,
                            text=True,
                        )
                        self.assertEqual(res.returncode, 2, f'stderr={res.stderr!r}')
                        self.assertTrue(sentinel.exists(), f'sentinel wiped for {tool.name} {argv}')
                        self.assertEqual(sorted(p.name for p in out_dir.iterdir()), ['sentinel.txt'])

    def test_convert_definitions_stages_writes_and_aborts_on_validation_or_import_failure(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            ref_root = self._make_minimal_ref(root)
            effects_dir = ref_root / 'shaders' / 'effects'
            runtime_dir = ref_root / 'shaders' / 'src' / 'runtime'
            runtime_dir.mkdir(parents=True)
            (runtime_dir / 'effect-validator.js').write_text(
                'export function validateEffectDefinition (def) {\n'
                '  const errors = []\n'
                '  if (!Array.isArray(def.passes) || def.passes.length === 0) {\n'
                '    errors.push("passes must be non-empty")\n'
                '  }\n'
                '  return errors\n'
                '}\n',
                encoding='utf-8',
            )
            bad_dir = effects_dir / 'synth' / 'zzzBad'
            bad_dir.mkdir(parents=True)
            (bad_dir / 'definition.js').write_text(
                'export default class ZzzBad {\n'
                '  name = "ZzzBad"\n'
                '  namespace = "synth"\n'
                '  func = "zzzBad"\n'
                '  globals = {}\n'
                '  passes = []\n'
                '}\n',
                encoding='utf-8',
            )
            (effects_dir / 'manifest.json').write_text(
                json.dumps({'synth/aaaGood': {'starter': True}, 'synth/zzzBad': {'starter': True}}),
                encoding='utf-8',
            )
            out_dir = root / 'out_defs'
            env = {
                **os.environ,
                'NM_REFERENCE_ROOT': str(ref_root),
                'NM_OUT_DIR': str(out_dir),
            }
            res = subprocess.run(
                ['node', str(CONVERT_DEFS)],
                cwd=str(REPO),
                env=env,
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res.returncode, 0, f'stderr={res.stderr!r}')
            self.assertIn('zzzBad', res.stderr)
            self.assertFalse(out_dir.exists(), 'no partial JSON files may be written on failure')

    def test_convert_definitions_omits_absent_outputs_on_compute_pass(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            ref_root = root / 'ref'
            effects_dir = ref_root / 'shaders' / 'effects'
            comp_dir = effects_dir / 'synth' / 'compProbe'
            comp_dir.mkdir(parents=True)
            (comp_dir / 'definition.js').write_text(
                'export default class CompProbe {\n'
                '  name = "CompProbe"\n'
                '  namespace = "synth"\n'
                '  func = "compProbe"\n'
                '  globals = {}\n'
                '  passes = [\n'
                '    {\n'
                '      name: "compute",\n'
                '      program: "p",\n'
                '      type: "compute",\n'
                '      inputs: {},\n'
                '      workgroups: [8, 8, 1],\n'
                '      storageBuffers: { buf: { binding: 0 } },\n'
                '      storageTextures: { vol: "volTex" }\n'
                '    }\n'
                '  ]\n'
                '  textures = {}\n'
                '}\n',
                encoding='utf-8',
            )
            (effects_dir / 'manifest.json').write_text(
                json.dumps({'synth/compProbe': {'starter': True}}),
                encoding='utf-8',
            )
            out_dir = root / 'out_comp'
            env = {
                **os.environ,
                'NM_REFERENCE_ROOT': str(ref_root),
                'NM_OUT_DIR': str(out_dir),
            }
            res = subprocess.run(
                ['node', str(CONVERT_DEFS), 'synth/compProbe'],
                cwd=str(REPO),
                env=env,
                capture_output=True,
                text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            emitted = json.loads((out_dir / 'synth' / 'compProbe.json').read_text(encoding='utf-8'))
            self.assertEqual(len(emitted['passes']), 1)
            p = emitted['passes'][0]
            self.assertNotIn('outputs', p)
            self.assertEqual(p['workgroups'], [8, 8, 1])
            self.assertEqual(p['storageBuffers'], {'buf': {'binding': 0}})
            self.assertEqual(p['storageTextures'], {'vol': 'volTex'})

    def test_convert_effects_ui_failure_preserves_existing_output_dir(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            ref_root = self._make_minimal_ref(root)
            (ref_root / 'shaders' / 'effects' / 'strings.en.json').unlink()
            out_dir = root / 'out_ui'
            out_dir.mkdir(parents=True)
            sentinel = out_dir / 'sentinel.txt'
            sentinel.write_text('keep\n', encoding='utf-8')
            env = {
                **os.environ,
                'NM_REFERENCE_ROOT': str(ref_root),
                'NM_OUT_DIR': str(out_dir),
            }
            res = subprocess.run(
                ['node', str(CONVERT_UI)],
                cwd=str(REPO),
                env=env,
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res.returncode, 0, f'stderr={res.stderr!r}')
            self.assertTrue(sentinel.exists(), 'failed convert-effects-ui run must not wipe NM_OUT_DIR')


if __name__ == '__main__':
    unittest.main()
