// dump-graph.mjs — ORACLE for the graph parity gate. Registers effects from the SAME JSONs the
// candidate loads (mirroring tools/export-graph.mjs, incl. the defineMap), then dumps the REFERENCE
// normalizeGraph(compileGraph(dsl), defineMap) — the backend-consumed render graph — as JSON
// { absPath: {ok, out} } per DSL.
//
//   NM_REFERENCE_ROOT=/path/to/noisemaker node tools/dump-graph.mjs <effectsDir> <file...>
import { resolve, join, dirname } from 'node:path'
import { fileURLToPath, pathToFileURL } from 'node:url'
import { readFileSync, readdirSync } from 'node:fs'

if (!process.env.NM_REFERENCE_ROOT) { console.error('NM_REFERENCE_ROOT is not set'); process.exit(3) }
const HERE = dirname(fileURLToPath(import.meta.url))
const REF = resolve(process.env.NM_REFERENCE_ROOT)
const { registerEffectAlias } = await import(pathToFileURL(resolve(REF, 'shaders/src/lang/effectAliases.js')).href)
const { registerParamAliases } = await import(pathToFileURL(resolve(REF, 'shaders/src/lang/paramAliases.js')).href)
const idx = await import(pathToFileURL(resolve(REF, 'shaders/src/index.js')).href)
const { compileGraph, registerEffect, registerOp, registerStarterOps, mergeIntoEnums, stdEnums, sanitizeEnumName } = idx
// normalizeGraph (reference-graph -> backend schema) is defined in this repo's export-graph.mjs.
const { normalizeGraph } = await import(pathToFileURL(join(HERE, 'export-graph.mjs')).href)

if (mergeIntoEnums && stdEnums) await mergeIntoEnums(stdEnums)
if (registerStarterOps) registerStarterOps()

const SENT = ['inputTex', 'inputTex3d', 'src', 'o0', 'o1']
const isStarterDef = (inst) => !((inst.passes || []).some(p => p.inputs && Object.values(p.inputs).some(v => SENT.includes(v))))

const effectsDir = resolve(process.argv[2])
const files = process.argv.slice(3)

const rels = []
for (const ns of readdirSync(effectsDir, { withFileTypes: true })) {
    if (!ns.isDirectory()) continue
    for (const f of readdirSync(join(effectsDir, ns.name))) if (f.endsWith('.json')) rels.push(`${ns.name}/${f}`)
}
rels.sort()
const allChoices = {}
const defineMap = {}
for (const rel of rels) {
    const inst = JSON.parse(readFileSync(join(effectsDir, rel), 'utf8'))
    const namespace = inst.namespace, func = inst.func
    // Reference canvas.js's loadEffectShaders() fetches each pass's glsl/wgsl over HTTP and
    // mutates instance.shaders[prog] BEFORE registerEffectWithRuntime() — that's what makes
    // expander.js's "Program collection" step (effectDef.shaders) non-empty in the live app.
    // This port's effect JSON never carries shader source at all (byte-identical .frag files
    // load from disk by name convention instead — see ARCHITECTURE.md "Shader corpus"), so
    // without an equivalent step here `effectDef.shaders` stays permanently empty and the
    // oracle's own `programs`/per-pass-clone `defines` can never be exercised — synthesize an
    // empty per-progName placeholder purely so that "Program collection" step (and this port's
    // own qt/noisemaker/compiler/expander.cpp mirror of it) has something to key defines onto.
    const shaders = {}
    for (const p of inst.passes || []) if (p.program) shaders[p.program] = shaders[p.program] || {}
    inst.shaders = shaders
    registerEffect(inst.func, inst)
    registerEffect(`${namespace}.${func}`, inst)
    registerEffect(`${namespace}/${func}`, inst)
    registerEffect(`${namespace}.${func}`, inst)
    const args = Object.entries(inst.globals || {}).map(([key, spec]) => {
        let enumPath = spec.enum || spec.enumPath
        if (spec.choices && !enumPath) {
            enumPath = `${namespace}.${func}.${key}`
            allChoices[namespace] = allChoices[namespace] || {}
            allChoices[namespace][func] = allChoices[namespace][func] || {}
            allChoices[namespace][func][key] = allChoices[namespace][func][key] || {}
            for (const [n, v] of Object.entries(spec.choices)) {
                if (n.endsWith(':')) continue
                allChoices[namespace][func][key][n] = { type: 'Number', value: v }
                const s = sanitizeEnumName ? sanitizeEnumName(n) : n; if (s && s !== n) allChoices[namespace][func][key][s] = { type: 'Number', value: v }
            }
        }
        return { name: key, type: spec.type === 'vec4' ? 'color' : spec.type, default: spec.default, enum: enumPath, enumPath, min: spec.min, max: spec.max, uniform: spec.uniform, choices: spec.choices, ...(spec.inheritsSeed && { inheritsSeed: true }) }
    })
    registerOp(`${namespace}.${func}`, { name: func, args })
    if (inst.hidden && inst.deprecatedBy) registerEffectAlias(`${namespace}.${func}`, inst.deprecatedBy)
    if (inst.paramAliases) registerParamAliases(`${namespace}.${func}`, inst.paramAliases)
    if (isStarterDef(inst)) registerStarterOps([`${namespace}.${func}`])
    const defs = {}
    for (const [key, spec] of Object.entries(inst.globals || {})) if (spec && spec.define) defs[key] = spec.define
    if (Object.keys(defs).length) defineMap[`${namespace}.${func}`] = defs
}
if (Object.keys(allChoices).length) await mergeIntoEnums(allChoices)

const out = {}
for (const f of files) {
    try {
        out[f] = { ok: true, out: normalizeGraph(compileGraph(readFileSync(f, 'utf8')), defineMap, idx.compile) }
    } catch (e) {
        out[f] = { ok: false, error: String(e && e.message || e) }
    }
}
process.stdout.write(JSON.stringify(out))
