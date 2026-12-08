#!/usr/bin/env node
// build-legacy-1x.mjs — Build or verify immutable content-addressed legacy 1.x
// effect definitions and raw GLSL shaders for `shaders 1*`.
//
// Extracts pinned 1.x release trees from a noisemaker reference git repository
// and writes deduplicated JSON under qt/noisemaker/legacy_1x/.
//
// Usage:
//   node tools/build-legacy-1x.mjs [--ref-repo <path>] [--check]

import { createHash } from 'node:crypto'
import { execFileSync } from 'node:child_process'
import { existsSync, mkdirSync, mkdtempSync, readdirSync, readFileSync, rmSync, statSync, writeFileSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { basename, dirname, join, relative, resolve } from 'node:path'
import { fileURLToPath, pathToFileURL } from 'node:url'

const __dirname = dirname(fileURLToPath(import.meta.url))
const REPO_ROOT = resolve(__dirname, '..')
const OUT_DIR = join(REPO_ROOT, 'qt', 'noisemaker', 'legacy_1x')

const EDITIONS = [
  { version: '1.5.48', tag: 'v1.5.48', revision: '8fe30fe6729f520fbb06951d0df7c2b86c2583c2' },
  { version: '1.0.359', tag: 'v1.0.359', revision: 'bd38cd7f91caab0914711022da72b24526640a16' },
  { version: '1.0.353', tag: 'v1.0.353', revision: '7c1ec2270057f89981b336aebad505fad351bc63' },
]

const LINE_MAP = {
  '1': '1.5.48',
  '1.5': '1.5.48',
  '1.5.48': '1.5.48',
  '1.0': '1.0.359',
  '1.0.359': '1.0.359',
  '1.0.353': '1.0.353',
}

const NAMESPACES = [
  'classicNoisedeck', 'filter', 'filter3d',
  'mixer', 'points', 'render', 'synth', 'synth3d',
]

function sha256Hex (data) {
  return createHash('sha256').update(data).digest('hex')
}

function projectGlobal (spec) {
  const out = {}
  if (spec.type !== undefined) out.type = spec.type
  if (spec.default !== undefined) out.default = spec.default
  if (spec.uniform !== undefined) out.uniform = spec.uniform
  if (spec.enum !== undefined) out.enum = spec.enum
  if (spec.enumPath !== undefined) out.enumPath = spec.enumPath
  if (spec.define !== undefined) out.define = spec.define
  if (spec.min !== undefined) out.min = spec.min
  if (spec.max !== undefined) out.max = spec.max
  if (spec.zero !== undefined) out.zero = spec.zero
  if (spec.choices !== undefined) out.choices = spec.choices
  if (spec.colorModeUniform !== undefined) out.colorModeUniform = spec.colorModeUniform
  if (spec.ui?.control === false || spec.ui?.hidden === true) {
    out.ui = {}
    if (spec.ui.control === false) out.ui.control = false
    if (spec.ui.hidden === true) out.ui.hidden = true
  }
  return out
}

function projectGlobals (globals) {
  if (!globals) return {}
  const out = {}
  for (const [k, v] of Object.entries(globals)) out[k] = projectGlobal(v)
  return out
}

function projectPass (pass) {
  const out = { name: pass.name, program: pass.program }
  out.inputs = pass.inputs || {}
  if (pass.uniforms !== undefined) out.uniforms = pass.uniforms
  out.outputs = pass.outputs || {}
  if (pass.drawMode !== undefined) out.drawMode = pass.drawMode
  if (pass.drawBuffers !== undefined) out.drawBuffers = pass.drawBuffers
  if (pass.count !== undefined) out.count = pass.count
  if (pass.countUniform !== undefined) out.countUniform = pass.countUniform
  if (pass.repeat !== undefined) out.repeat = pass.repeat
  if (pass.blend !== undefined) out.blend = pass.blend
  if (pass.conditions !== undefined) out.conditions = pass.conditions
  if (pass.defines !== undefined) out.defines = pass.defines
  if (pass.clear !== undefined) out.clear = pass.clear
  if (pass.type !== undefined) out.type = pass.type
  if (pass.entryPoint !== undefined) out.entryPoint = pass.entryPoint
  if (pass.workgroups !== undefined) out.workgroups = pass.workgroups
  if (pass.storageBuffers !== undefined) out.storageBuffers = pass.storageBuffers
  if (pass.storageTextures !== undefined) out.storageTextures = pass.storageTextures
  return out
}

function projectTextures (textures, is3D) {
  if (!textures) return undefined
  const out = {}
  for (const [id, spec] of Object.entries(textures)) {
    const t = {}
    if (spec.width !== undefined) t.width = spec.width
    if (spec.height !== undefined) t.height = spec.height
    if (spec.depth !== undefined) t.depth = spec.depth
    if (is3D || spec.is3D) t.is3D = true
    if (spec.mipmaps !== undefined) t.mipmaps = spec.mipmaps
    if (spec.persistent !== undefined) t.persistent = spec.persistent
    if (spec.filter !== undefined) t.filter = spec.filter
    t.format = spec.format || 'rgba16f'
    out[id] = t
  }
  return out
}

function projectDefinition (instance, namespace, dirName, manifest) {
  const func = instance.func || dirName
  const def = {
    name: instance.name || func,
    namespace: instance.namespace || namespace,
    func,
  }
  const mentry = manifest ? manifest[`${namespace}/${dirName}`] : undefined
  def.starter = mentry !== undefined ? Boolean(mentry && mentry.starter) : Boolean(instance.starter)
  if (instance.tags) def.tags = instance.tags
  if (instance.description) def.description = instance.description
  def.globals = projectGlobals(instance.globals)
  def.passes = (instance.passes || []).map(projectPass)
  def.textures = projectTextures(instance.textures, false) || {}
  if (instance.uniformLayout) def.uniformLayout = instance.uniformLayout
  if (instance.uniformLayouts) def.uniformLayouts = instance.uniformLayouts
  if (instance.textures3d) {
    Object.assign(def.textures, projectTextures(instance.textures3d, true))
  }
  if (instance.defaultProgram !== undefined) def.defaultProgram = instance.defaultProgram
  if (instance.outputTex !== undefined) def.outputTex = instance.outputTex
  if (instance.outputTex3d !== undefined) def.outputTex3d = instance.outputTex3d
  if (instance.outputGeo !== undefined) def.outputGeo = instance.outputGeo
  if (instance.outputXyz !== undefined) def.outputXyz = instance.outputXyz
  if (instance.outputVel !== undefined) def.outputVel = instance.outputVel
  if (instance.outputRgba !== undefined) def.outputRgba = instance.outputRgba
  if (instance.externalTexture !== undefined) def.externalTexture = instance.externalTexture
  if (instance.externalMesh !== undefined) def.externalMesh = instance.externalMesh
  if (instance.builtinMeshes !== undefined) {
    def.builtinMeshes = Object.entries(instance.builtinMeshes).map(([name, path]) => ({ name, path }))
  }
  if (instance.hidden) def.hidden = true
  if (instance.deprecatedBy) def.deprecatedBy = instance.deprecatedBy
  if (instance.paramAliases !== undefined) def.paramAliases = instance.paramAliases
  return def
}

function walkFiles (root) {
  const files = []
  function rec (dir) {
    for (const entry of readdirSync(dir, { withFileTypes: true }).sort((a, b) => a.name.localeCompare(b.name))) {
      const full = join(dir, entry.name)
      if (entry.isDirectory()) rec(full)
      else if (entry.isFile()) files.push(full)
    }
  }
  rec(root)
  return files
}

async function extractEdition (refRepo, revision) {
  const work = mkdtempSync(join(tmpdir(), 'nm-qt-1x-'))
  try {
    const tarBuf = execFileSync(
      'git',
      ['-C', refRepo, 'archive', '--format=tar', revision, '--', 'shaders/effects', 'shaders/src', 'share/palettes.json'],
      { maxBuffer: 256 * 1024 * 1024 }
    )
    execFileSync('tar', ['-xf', '-', '-C', work], { input: tarBuf })
    writeFileSync(join(work, 'package.json'), '{"type":"module"}\n', 'utf8')

    const effectsRoot = join(work, 'shaders', 'effects')
    const manifestPath = join(effectsRoot, 'manifest.json')
    const manifest = existsSync(manifestPath) ? JSON.parse(readFileSync(manifestPath, 'utf8')) : null

    const digestHash = createHash('sha256')
    for (const full of walkFiles(effectsRoot)) {
      const rel = relative(effectsRoot, full).replace(/\\/g, '/')
      const raw = readFileSync(full)
      digestHash.update(`${rel}\0${raw.length}\0${sha256Hex(raw)}\n`)
    }
    const contentDigest = digestHash.digest('hex')

    const effects = {}
    const shaders = {}
    for (const ns of NAMESPACES) {
      const nsDir = join(effectsRoot, ns)
      if (!existsSync(nsDir)) continue
      for (const dirName of readdirSync(nsDir).sort()) {
        const effectDir = join(nsDir, dirName)
        if (!statSync(effectDir).isDirectory()) continue
        const defJs = join(effectDir, 'definition.js')
        let func = dirName
        if (existsSync(defJs)) {
          const mod = await import(`${pathToFileURL(defJs).href}?rev=${revision}`)
          const d = mod.default
          const instance = typeof d === 'function' ? new d() : d
          const def = projectDefinition(instance, ns, dirName, manifest)
          func = def.func
          // Store raw JSON string so declaration order (globals/inputs/outputs)
          // is preserved verbatim when C++ EffectRegistry parses raw bytes.
          effects[`${ns}/${func}`] = JSON.stringify(def)
        }

        const glslDir = join(effectDir, 'glsl')
        if (existsSync(glslDir) && statSync(glslDir).isDirectory()) {
          for (const file of readdirSync(glslDir).sort()) {
            const full = join(glslDir, file)
            if (!statSync(full).isFile()) continue
            let outName = null
            if (file.endsWith('.glsl')) outName = `${basename(file, '.glsl')}.frag`
            else if (file.endsWith('.vert') || file.endsWith('.frag')) outName = file
            if (!outName) continue
            shaders[`${ns}/${func}/${outName}`] = readFileSync(full, 'utf8')
          }
        }
      }
    }

    return { contentDigest, effects, shaders }
  } finally {
    rmSync(work, { recursive: true, force: true })
  }
}

function checkExisting () {
  const editionsPath = join(OUT_DIR, 'editions.json')
  const catalogPath = join(OUT_DIR, 'catalog.json')
  const shadersPath = join(OUT_DIR, 'shaders.json')
  for (const p of [editionsPath, catalogPath, shadersPath]) {
    if (!existsSync(p)) {
      console.error(`Missing legacy 1.x artifact: ${p}`)
      process.exit(1)
    }
  }
  const editionsDoc = JSON.parse(readFileSync(editionsPath, 'utf8'))
  const catalog = JSON.parse(readFileSync(catalogPath, 'utf8'))
  const shaders = JSON.parse(readFileSync(shadersPath, 'utf8'))

  const editions = editionsDoc.editions || {}
  const lineMap = editionsDoc.lineMap || {}
  for (const [alias, target] of Object.entries(lineMap)) {
    if (!editions[target]) {
      console.error(`lineMap[${alias}] -> '${target}' not present in editions`)
      process.exit(1)
    }
  }
  for (const expected of EDITIONS) {
    const ed = editions[expected.version]
    if (!ed) {
      console.error(`Missing expected legacy edition ${expected.version}`)
      process.exit(1)
    }
    if (ed.revision !== expected.revision) {
      console.error(`Revision mismatch for ${expected.version}: got ${ed.revision}, want ${expected.revision}`)
      process.exit(1)
    }
    const effectKeys = Object.keys(ed.effects || {})
    if (effectKeys.length < 200) {
      console.error(`Edition ${expected.version} has too few effects: ${effectKeys.length}`)
      process.exit(1)
    }
    for (const [effKey, hash] of Object.entries(ed.effects)) {
      const raw = catalog[hash]
      if (typeof raw !== 'string') {
        console.error(`Missing catalog blob ${hash} for ${expected.version}:${effKey}`)
        process.exit(1)
      }
      if (sha256Hex(raw) !== hash) {
        console.error(`Digest mismatch for catalog blob ${hash} (${expected.version}:${effKey})`)
        process.exit(1)
      }
    }
    for (const [shKey, hash] of Object.entries(ed.shaders || {})) {
      const src = shaders[hash]
      if (typeof src !== 'string') {
        console.error(`Missing shader blob ${hash} for ${expected.version}:${shKey}`)
        process.exit(1)
      }
      if (sha256Hex(src) !== hash) {
        console.error(`Digest mismatch for shader blob ${hash} (${expected.version}:${shKey})`)
        process.exit(1)
      }
    }
  }
  console.log(
    `Verified ${Object.keys(editions).length} immutable legacy 1.x editions `
    + `(${Object.keys(catalog).length} unique definitions, ${Object.keys(shaders).length} unique GLSL shaders)`
  )
}

async function main () {
  const argv = process.argv.slice(2)
  if (argv.includes('--check')) {
    checkExisting()
    return
  }
  const idx = argv.indexOf('--ref-repo')
  const refRepo = idx >= 0 && argv[idx + 1]
    ? resolve(argv[idx + 1])
    : resolve(process.env.NM_LEGACY_1X_REPO || process.env.NM_REFERENCE_ROOT || '')
  if (!refRepo || !existsSync(join(refRepo, '.git'))) {
    console.error('Pass --ref-repo <noisemaker-git-checkout> or set NM_REFERENCE_ROOT / NM_LEGACY_1X_REPO')
    process.exit(2)
  }

  const catalog = {}
  const shaders = {}
  const editions = {}

  for (const spec of EDITIONS) {
    process.stderr.write(`[legacy-1x] extracting ${spec.tag} (${spec.revision.slice(0, 8)})...\n`)
    const extracted = await extractEdition(refRepo, spec.revision)
    const effectRefs = {}
    for (const [k, rawJson] of Object.entries(extracted.effects).sort((a, b) => a[0].localeCompare(b[0]))) {
      const h = sha256Hex(rawJson)
      catalog[h] = rawJson
      effectRefs[k] = h
    }
    const shaderRefs = {}
    for (const [k, src] of Object.entries(extracted.shaders).sort((a, b) => a[0].localeCompare(b[0]))) {
      const h = sha256Hex(src)
      shaders[h] = src
      shaderRefs[k] = h
    }
    editions[spec.version] = {
      tag: spec.tag,
      revision: spec.revision,
      contentDigest: extracted.contentDigest,
      effects: effectRefs,
      shaders: shaderRefs,
    }
    process.stderr.write(
      `[legacy-1x] ${spec.version}: ${Object.keys(effectRefs).length} effects, ${Object.keys(shaderRefs).length} GLSL shaders\n`
    )
  }

  const sortedObj = (obj) => {
    const out = {}
    for (const k of Object.keys(obj).sort()) out[k] = obj[k]
    return out
  }

  mkdirSync(OUT_DIR, { recursive: true })
  writeFileSync(
    join(OUT_DIR, 'editions.json'),
    JSON.stringify({ format: 'noisemaker-legacy-1x-store', version: 1, lineMap: LINE_MAP, editions }, null, 2) + '\n',
    'utf8'
  )
  writeFileSync(join(OUT_DIR, 'catalog.json'), JSON.stringify(sortedObj(catalog)) + '\n', 'utf8')
  writeFileSync(join(OUT_DIR, 'shaders.json'), JSON.stringify(sortedObj(shaders)) + '\n', 'utf8')
  checkExisting()
}

main().catch(err => {
  console.error(err?.stack || err?.message || err)
  process.exit(1)
})
