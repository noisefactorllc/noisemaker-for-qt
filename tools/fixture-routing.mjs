// Migrate once at the pinned source. Device checks and the pixel sweep use
// identical programs except for compiler-only witnesses of camera migrations.
import assert from 'node:assert/strict'
import { execFileSync } from 'node:child_process'
import { createHash } from 'node:crypto'
import { copyFileSync, mkdtempSync, readFileSync, readdirSync, rmSync, writeFileSync, existsSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { basename, dirname, join, resolve } from 'node:path'
import { fileURLToPath, pathToFileURL } from 'node:url'
import { compileFixture, editionPin } from './fixture-edition.mjs'
import { bootstrapReference, normalizeGraph } from './export-graph.mjs'

const root = dirname(dirname(fileURLToPath(import.meta.url)))
const originals = join(root, 'parity/programs')
const hash = data => createHash('sha256').update(data).digest('hex')
const cameraLine = /^camera\(.*\)$/gm

function statement (camera) {
  const vector = v => '[' + v.join(', ') + ']'
  return 'camera(pos: ' + vector(camera.pos) + ', target: ' + vector(camera.target) +
    ', up: ' + vector(camera.up) + ', fov: ' + (camera.fov ?? 60) + ', height: ' + camera.height + ')'
}

function dumpGraph (source) {
  const dir = mkdtempSync(join(tmpdir(), 'nm-route-'))
  try {
    const input = join(dir, 'program.dsl')
    writeFileSync(input, source)
    const binary = process.env.NM_RENDER || join(root, 'qt/build/nm-render')
    return JSON.parse(execFileSync(binary, ['--dump-graph', input], { cwd: root, maxBuffer: 1 << 26 }))
  } finally {
    rmSync(dir, { recursive: true, force: true })
  }
}

async function refusal (ref, source, expected) {
  let reference
  try {
    await compileFixture(ref, source)
  } catch (error) {
    reference = error
  }
  assert.equal(reference?.code, 'ERR_COMPILATION_FAILED', source)
  assert.deepEqual(reference.diagnostics.map(d => [d.code, d.severity]), expected)
  return { source, code: reference.code, diagnostics: JSON.parse(JSON.stringify(reference.diagnostics)) }
}

async function route (ref, id, original) {
  // Bootstrap the reference grammar before importing the migration module.
  const { migrate, MIGRATED_CAMERA, MESH_MIGRATED_CAMERA } =
    await import(pathToFileURL(join(process.env.NM_REFERENCE_ROOT, 'shaders/src/lang/migration.js')))
  const migration = migrate(original)
  const record = { original, originalSha256: hash(original), migration }
  const camera = migration.source.match(cameraLine) ?? []
  const input = migration.source
  const failures = migration.report.filter(r => r.kind === 'failed')
  assert.deepEqual(failures, [], id)
  if (id === 'solid') {
    assert.equal(record.originalSha256, 'c0c53ed6fdd9783489c9fd4817f2c526d74d6d06fa4496d6e3224624da544fef')
    assert.deepEqual(migration.revision, { from: 0, to: 9 })
    const refusals = []
    for (const source of [original, input, original.replace('\n', '\nshaders 1\n')]) {
      refusals.push(await refusal(ref, source, [['S002', 'warning'], ['S009', 'error']]))
    }
    return { ...record, lane: 'matched-refusal', refusals, ...editionPin('1') }
  }
  if (camera.length) {
    assert.equal(camera.length, 1, id)
    assert.doesNotMatch(original, cameraLine)
    // Point renderers migrate their field of view. Mesh zoom migrates to height.
    if (id === 'heightGrid_pointsRender_perspective') {
      assert.equal(camera[0], statement({ ...MIGRATED_CAMERA, fov: 70 }), id)
    } else if (id === 'meshRenderCustom' || id === 'meshRenderParams') {
      const height = id === 'meshRenderCustom' ? 1.25 : 1.538462
      assert.equal(camera[0], statement({ ...MESH_MIGRATED_CAMERA, height }), id)
    } else {
      assert.ok([MIGRATED_CAMERA, MESH_MIGRATED_CAMERA].some(c => statement(c) === camera[0]), id)
    }
    const witness = input.replace(/^camera\(.*\)\n/m, '')
    assert.doesNotMatch(witness, cameraLine)
    return { ...record, lane: 'excluded-experimental', witness }
  }
  const version = /^shaders\s+(1(?:\.\d+){0,2})$/m.exec(input)?.[1]
  const lane = version ? 'legacy' : 'stable'
  if (version) Object.assign(record, editionPin(version))
  return { ...record, lane, input, inputSha256: hash(input) }
}

function supplemental (records) {
  const read = path => readFileSync(join(process.env.NM_REFERENCE_ROOT, path), 'utf8')
  const add = (id, origin, input, required) => {
    assert.ok(input && !records[id], id)
    assert.doesNotMatch(input, cameraLine)
    records[id] = { lane: 'stable', origin, input, inputSha256: hash(input), required }
    return records[id]
  }
  const points = ['attractor', 'buddhabrot', 'dla', 'flock', 'flow', 'hydraulic', 'lenia', 'life', 'physarum', 'physical']
  for (const effect of [...points.map(name => 'points/' + name), 'render/pointsEmit', 'render/renderLit3d']) {
    const path = 'shaders/effects/' + effect + '/parity-case.json'
    const fixture = JSON.parse(read(path))
    assert.ok(fixture.effects.includes(effect), path)
    const keys = [effect.replace('/', '.')]
    if (effect === 'render/pointsEmit') keys.push('render.pointsRender')
    add('authority-' + basename(effect), path, fixture.dsl, keys)
  }

  const landscape = 'shaders/tests/test_heightmap_landscape.mjs'
  const source = read(landscape)
  const terrain = add('authority-landscape', landscape, source.split('const dsl = `')[1].split('`')[0],
    ['synth3d.heightmap3d', 'render.renderLandscape3d'])
  terrain.surfaces = {}
  for (const [name, key] of [['o1', 'height'], ['o2', 'texel']]) {
    const body = source.split('const ' + key + ' = {')[1].split('}')[0]
    const [, width, height] = /width: (\d+), height: (\d+)/.exec(body).map(Number)
    const data = JSON.parse(/data: (\[[^\]]+\])/.exec(body)[1])
    assert.equal(data.length, width * height * 4)
    terrain.surfaces[name] = { width, height, data }
  }

  const mesh = 'shaders/tests/test_w25_starters_render.mjs'
  const meshInput = read(mesh).split("const meshBase = '")[1].split("'")[0].replaceAll('\\n', '\n')
  add('authority-meshRender', mesh, meshInput, ['render.meshLoader', 'render.meshRender']).mesh = 'share/meshes/cube.obj'
  const billboard = 'shaders/tests/test_billboard_depth.mjs'
  const input = read(billboard).split('const independentSizes =')[1].split('await r.compile(`')[1].split('`')[0]
  add('authority-billboard', billboard, input, ['render.pointsBillboardRender'])
  add('coverage-heightGrid', 'authored', `search synth, points, render
testPattern(pattern: gradient).write(o1)
testPattern(pattern: colorBars).write(o2)
noise(seed: 1).pointsEmit(stateSize: x64)
  .heightGrid(heightTex: read(o1), diffuseTex: read(o2), gridScale: 80, heightScale: 25)
  .pointsBillboardRender(viewMode: perspective, pointSize: 2, density: 100).write(o0)
render(o0)`, ['points.heightGrid', 'render.pointsBillboardRender'])
}

export async function fixtureSet (ref) {
  const records = {}
  for (const file of readdirSync(originals).filter(name => name.endsWith('.dsl')).sort()) {
    const id = basename(file, '.dsl')
    const record = await route(ref, id, readFileSync(join(originals, file), 'utf8'))
    records[id] = record
  }
  supplemental(records)
  return records
}

export function routeDigest (records) {
  return hash(JSON.stringify(records))
}

async function stage (dir) {
  const coverage = JSON.parse(readFileSync(join(root, 'parity/effect-fixture-coverage.json')))
  const git = (...args) => execFileSync('git', ['-C', process.env.NM_REFERENCE_ROOT, ...args])
  assert.equal(git('rev-parse', '--verify', 'HEAD^{commit}').toString().trim(), coverage.reference_commit,
    'fixture reference checkout differs from the coverage pin')
  const ref = await bootstrapReference()
  const records = await fixtureSet(ref)
  assert.equal(routeDigest(records), coverage.route_sha256, 'unreviewed fixture or migration change')
  assert.deepEqual(readdirSync(dir), [])
  let compiled = 0
  for (const [id, record] of Object.entries(records)) {
    if (record.lane === 'matched-refusal') {
      for (const { source, code, diagnostics } of record.refusals) {
        const actual = dumpGraph(source)
        assert.equal(actual.ok, false, id)
        assert.equal(actual.code, code, id)
        assert.deepEqual(actual.diagnostics, diagnostics, source)
      }
      continue
    }
    if (record.lane === 'excluded-experimental') {
      const actual = dumpGraph(record.witness)
      assert.equal(actual.ok, true, actual.error)
      const oracle = normalizeGraph(ref.compileGraph(record.witness), ref.defineMap, ref.compile)
      assert.deepEqual(actual.out, JSON.parse(JSON.stringify(oracle)), id)
      compiled++
      continue
    }
    assert.ok(['stable', 'legacy'].includes(record.lane))
    writeFileSync(join(dir, id + '.dsl'), record.input)
    const mesh = join(originals, id + '.obj')
    const target = join(dir, id + '.obj')
    if (record.mesh) writeFileSync(target, git('show', coverage.reference_commit + ':' + record.mesh))
    else if (existsSync(mesh)) copyFileSync(mesh, target)
    if (record.surfaces) writeFileSync(join(dir, id + '.surfaces.json'), JSON.stringify(record.surfaces))
  }
  const names = readdirSync(dir).filter(file => file.endsWith('.dsl')).sort()
  assert.deepEqual(names, coverage.render_fixtures)
  writeFileSync(join(dirname(dir), 'fixture-routes.json'), JSON.stringify(records, null, 2) + '\n')
  console.log('Fixture routing verified ' + compiled + ' camera witnesses and ' + names.length + ' render inputs')
}

if (process.argv[1] && pathToFileURL(process.argv[1]).href === import.meta.url) {
  await stage(resolve(process.argv[2]))
}
