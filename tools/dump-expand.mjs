// dump-expand.mjs — ORACLE for the expander parity gate. Registers effects/ops/enums/aliases/
// starters from the SAME effect JSONs the candidate loads (mirroring tools/export-graph.mjs), then
// dumps the REFERENCE expand(validate(parse(lex(src)))) output as JSON { absPath: {ok, out} }.
// out = {passes, errors, programs, textureSpecs, renderSurface}.
//
//   NM_REFERENCE_ROOT=/path/to/noisemaker node tools/dump-expand.mjs <effectsDir> <file...>
import { resolve, join } from 'node:path'
import { pathToFileURL } from 'node:url'
import { readFileSync, readdirSync } from 'node:fs'

if (!process.env.NM_REFERENCE_ROOT) { console.error('NM_REFERENCE_ROOT is not set'); process.exit(3) }
const REF = resolve(process.env.NM_REFERENCE_ROOT)
const { lex } = await import(pathToFileURL(resolve(REF, 'shaders/src/lang/lexer.js')).href)
const { parse } = await import(pathToFileURL(resolve(REF, 'shaders/src/lang/parser.js')).href)
const { validate, registerStarterOps } = await import(pathToFileURL(resolve(REF, 'shaders/src/lang/validator.js')).href)
const { expand } = await import(pathToFileURL(resolve(REF, 'shaders/src/runtime/expander.js')).href)
const { registerEffect } = await import(pathToFileURL(resolve(REF, 'shaders/src/runtime/registry.js')).href)
const { registerOp } = await import(pathToFileURL(resolve(REF, 'shaders/src/lang/ops.js')).href)
const { mergeIntoEnums } = await import(pathToFileURL(resolve(REF, 'shaders/src/lang/enums.js')).href)
const { registerEffectAlias } = await import(pathToFileURL(resolve(REF, 'shaders/src/lang/effectAliases.js')).href)
const { registerParamAliases } = await import(pathToFileURL(resolve(REF, 'shaders/src/lang/paramAliases.js')).href)

function isValidIdentifier(n) { return /^[a-zA-Z_][a-zA-Z0-9_]*$/.test(n) }
function sanitizeEnumName(name) {
    let r = name.replace(/\s+(.)/g, (_, c) => c.toUpperCase()).replace(/\s+/g, '').replace(/[^a-zA-Z0-9_]/g, '')
    return isValidIdentifier(r) ? r : null
}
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
const starterNames = []
for (const rel of rels) {
    const inst = JSON.parse(readFileSync(join(effectsDir, rel), 'utf8'))
    const namespace = inst.namespace, func = inst.func
    // See tools/dump-graph.mjs's identical synthesis for why: the reference's live runtime
    // populates effectDef.shaders by fetching glsl/wgsl over HTTP before registration; this
    // port's JSON never carries shader source at all, so without a placeholder here
    // expander.js's "Program collection" step (and this port's own expander.cpp mirror of it)
    // can never populate `programs` per-pass-clone defines.
    const shaders = {}
    for (const p of inst.passes || []) if (p.program) shaders[p.program] = shaders[p.program] || {}
    inst.shaders = shaders
    registerEffect(inst.func, inst)
    registerEffect(`${namespace}.${func}`, inst)
    registerEffect(`${namespace}/${func}`, inst)
    registerEffect(`${namespace}.${func}`, inst)
    const choicesToRegister = {}
    const args = Object.entries(inst.globals || {}).map(([key, spec]) => {
        let enumPath = spec.enum || spec.enumPath
        if (spec.choices && !enumPath) {
            enumPath = `${namespace}.${func}.${key}`
            choicesToRegister[namespace] = choicesToRegister[namespace] || {}
            choicesToRegister[namespace][func] = choicesToRegister[namespace][func] || {}
            choicesToRegister[namespace][func][key] = {}
            for (const [n, v] of Object.entries(spec.choices)) {
                if (n.endsWith(':')) continue
                choicesToRegister[namespace][func][key][n] = { type: 'Number', value: v }
                const s = sanitizeEnumName(n); if (s && s !== n) choicesToRegister[namespace][func][key][s] = { type: 'Number', value: v }
            }
        }
        return { name: key, type: spec.type === 'vec4' ? 'color' : spec.type, default: spec.default, enum: enumPath, enumPath, min: spec.min, max: spec.max, uniform: spec.uniform, choices: spec.choices, ...(spec.inheritsSeed && { inheritsSeed: true }) }
    })
    registerOp(`${namespace}.${func}`, { name: func, args })
    if (Object.keys(choicesToRegister).length) await mergeIntoEnums(choicesToRegister)
    if (inst.hidden && inst.deprecatedBy) registerEffectAlias(`${namespace}.${func}`, inst.deprecatedBy)
    if (inst.paramAliases) registerParamAliases(`${namespace}.${inst.func}`, inst.paramAliases)
    if (isStarterDef(inst)) starterNames.push(`${namespace}.${func}`)
}
registerStarterOps(starterNames)

const out = {}
for (const f of files) {
    try {
        out[f] = { ok: true, out: expand(validate(parse(lex(readFileSync(f, 'utf8'))))) }
    } catch (e) {
        out[f] = { ok: false, error: String(e && e.message || e) }
    }
}
process.stdout.write(JSON.stringify(out))
