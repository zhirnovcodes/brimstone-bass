// Audio-cost benchmark: runs brimstone-bass.wasm in Node, outside the browser, with the state Brimstone has in
// ivan-daw's preset AllInstruments (mobile), and times bb_process over 10 s of 128-frame blocks at 48 kHz.
//
//   node tools/bench/bench.mjs [path/to/brimstone-bass.wasm] [--baseline old.wasm] [--save dir] [--compare dir] [--runs n]
//
// Default wasm: build/web/brimstone-bass.wasm. --baseline times an older build too, run for run interleaved with
// this one (a laptop's speed drifts between runs), and prints the largest difference between the two renders.
// --save writes each scenario's render (raw float32, L then R) so a later build can be checked against it with
// --compare. Differences are in dB below full scale; -inf = bit-identical.
// A script, not a CI gate: timings depend on the machine.

import { readFileSync, writeFileSync, mkdirSync, existsSync } from 'node:fs'
import { join, dirname } from 'node:path'
import { fileURLToPath } from 'node:url'

const root = join(dirname(fileURLToPath(import.meta.url)), '..', '..')
const args = process.argv.slice(2)
const option = (name) => {
    const i = args.indexOf(name)
    if (i < 0) return null
    const value = args[i + 1]
    args.splice(i, 2)
    return value
}
const saveDir = option('--save')
const compareDir = option('--compare')
const baselinePath = option('--baseline')
const runs = Number(option('--runs') ?? 7)
const wasmPath = args[0] ?? join(root, 'build', 'web', 'brimstone-bass.wasm')

const RATE = 48000
const BLOCK = 128
const SECONDS = 10
const BLOCKS = Math.ceil((SECONDS * RATE) / BLOCK)
const BPM = 120

// Brimstone in AllInstruments (ivan-daw apps/daw/public/presets/allinstruments.mobile.json, node n9).
const PRESET = {
    filterDw1: 0.99375, filterPos1: 0.7, reverbDw1: 0, reverbFeedback1: 0.2, delayDw1: 0, delayTime1: 0.6360577,
    filterDw2: 0.5375, filterPos2: 0.75625, reverbDw2: 0.3, reverbFeedback2: 0.2, delayDw2: 0.2, delayTime2: 0.6923077,
    oscMix: 0.3875, lfo1Amp: 0.3875, lfo1Time: 0.6236842, lfo2Amp: 0, lfo2Time: 0.4736842,
    lfo1Type: 3, lfo1Map: 1, lfo1Sync: 1, lfo1Retrig: 0, lfo1Offset: 0,
    lfo2Type: 2, lfo2Map: 7, lfo2Sync: 1, lfo2Retrig: 0, lfo2Offset: 0,
    osc1On: 1, osc1Sample: 0, osc1Vol: 1, osc1Pan: 0, osc2On: 1, osc2Sample: 2, osc2Vol: 1, osc2Pan: 0,
    osc1Attack: 0, osc1Release: 0, osc2Attack: 0, osc2Release: 0,
    unisonValue: 0.15, unisonVoices: 0, mixType: 1,
    lfo3Amp: 0, lfo3Time: 0.4736842, lfo3Type: 2, lfo3Map: 12, lfo3Sync: 1, lfo3Retrig: 0, lfo3Offset: 0,
    osc1Oct: -3, osc2Oct: -2, osc1Detune: 0, osc2Detune: 0,
    osc1Sustain: 0.45446, osc1Decay: 0.06459, osc2Sustain: 0.59741, osc2Decay: 0.1,
}
const FX_ORDER = [[2, 0, 1], [2, 0, 1]]

const noFx = { filterDw1: 0, reverbDw1: 0, delayDw1: 0, filterDw2: 0, reverbDw2: 0, delayDw2: 0 }
const held = (notes) => notes.map((note) => ({ frame: 0, status: 0x90, d1: note, d2: 100 }))
// An arpeggio like Choko's: 1/8 notes at 120 BPM, 80% gate, every fourth one overlapping the next.
const arp = () => {
    const events = []
    const notes = [36, 43, 48, 43]
    const step = (60 / BPM / 2) * RATE
    for (let k = 0; k * step < SECONDS * RATE; ++k) {
        const on = Math.round(k * step)
        const off = Math.round(on + step * (k % 4 === 3 ? 1.5 : 0.8))
        events.push({ frame: on, status: 0x90, d1: notes[k % 4], d2: 100 })
        events.push({ frame: off, status: 0x80, d1: notes[k % 4], d2: 0 })
    }
    return events.sort((a, b) => a.frame - b.frame)
}

const SCENARIOS = [
    { name: 'preset, one note held', state: {}, events: held([36]) },
    { name: 'preset, two notes held', state: {}, events: held([36, 43]) },
    { name: 'preset, arpeggio (1/8, some overlap)', state: {}, events: arp() },
    { name: 'all effects off', state: noFx, events: held([36]) },
    { name: 'filter only', state: { ...noFx, filterDw1: PRESET.filterDw1, filterDw2: PRESET.filterDw2 }, events: held([36]) },
    { name: 'reverb only', state: { ...noFx, reverbDw1: 0.3, reverbDw2: PRESET.reverbDw2 }, events: held([36]) },
    { name: 'delay only', state: { ...noFx, delayDw1: 0.2, delayDw2: PRESET.delayDw2 }, events: held([36]) },
    { name: 'osc 2 off', state: { osc2On: 0 }, events: held([36]) },
    { name: 'one short note, then its tail', state: {}, events: [...held([36]), { frame: 24000, status: 0x80, d1: 36, d2: 0 }] },
    { name: 'preset, LFO 1 off (filter cutoff still)', state: { lfo1Amp: 0 }, events: held([36]) },
    { name: 'no notes (transport playing)', state: {}, events: [] },
]

// --- wasm ---------------------------------------------------------------------------------------------------

const params = JSON.parse(readFileSync(join(root, 'params.json'), 'utf8')).params
const paramIndex = Object.fromEntries(params.map((p, i) => [p.id, i]))
const sampleList = JSON.parse(readFileSync(join(root, 'samples', 'samples.json'), 'utf8')).samples

function readWav(path) {
    const b = readFileSync(path)
    let offset = 12
    let format = null
    while (offset + 8 <= b.length) {
        const id = b.toString('ascii', offset, offset + 4)
        const size = b.readUInt32LE(offset + 4)
        const body = offset + 8
        if (id === 'fmt ') {
            format = { channels: b.readUInt16LE(body + 2), rate: b.readUInt32LE(body + 4), bits: b.readUInt16LE(body + 14) }
        } else if (id === 'data') {
            if (!format || format.bits !== 16) throw new Error(`${path}: only 16-bit PCM`)
            const frames = Math.floor(size / (2 * format.channels))
            const ch = Array.from({ length: format.channels }, () => new Float32Array(frames))
            for (let i = 0; i < frames; ++i) {
                for (let c = 0; c < format.channels; ++c) {
                    ch[c][i] = b.readInt16LE(body + (i * format.channels + c) * 2) / 32768
                }
            }
            return { rate: format.rate, left: ch[0], right: ch[1] ?? null }
        }
        offset = body + size + (size & 1)
    }
    throw new Error(`${path}: no data chunk`)
}
const wavs = sampleList.map((s) => readWav(join(root, 'samples', s.file)))

const module = await WebAssembly.compile(readFileSync(wasmPath))
const baseline = baselinePath ? await WebAssembly.compile(readFileSync(baselinePath)) : null

async function makeEngine(module, scenario) {
    const instance = await WebAssembly.instantiate(module, { env: { emscripten_notify_memory_growth() {} } })
    const core = instance.exports
    core._initialize?.()
    const f32 = () => new Float32Array(core.memory.buffer)
    const copy = (data) => {
        const ptr = core.bb_alloc(data.length * 4)
        f32().set(data, ptr >> 2)
        return ptr
    }
    const engine = core.bb_create(RATE, 1234)
    wavs.forEach((w, i) => {
        const s = sampleList[i]
        const left = copy(w.left)
        const right = w.right ? copy(w.right) : 0
        core.bb_set_sample(engine, i, left, right, w.left.length, w.rate, s.rootNote, s.attack, s.loop, s.release, 0)
    })
    for (const [id, value] of Object.entries({ ...PRESET, ...scenario.state })) {
        if (!(id in paramIndex)) throw new Error(`unknown parameter ${id}`)
        core.bb_set_param(engine, paramIndex[id], value)
    }
    FX_ORDER.forEach((o, osc) => core.bb_set_fx_order(engine, osc, ...o))
    const left = core.bb_alloc(BLOCK * 4)
    const right = core.bb_alloc(BLOCK * 4)
    core.bb_transport(engine, 1, BPM, 0, 4, 4, 0)
    return { core, engine, left, right, f32 }
}

// Renders the scenario; returns ms per block of bb_process (and the render when wanted).
async function run(module, scenario, keep) {
    const { core, engine, left, right, f32 } = await makeEngine(module, scenario)
    const out = keep ? new Float32Array(BLOCKS * BLOCK * 2) : null
    let e = 0
    let total = 0
    for (let b = 0; b < BLOCKS; ++b) {
        const start = b * BLOCK
        while (e < scenario.events.length && scenario.events[e].frame < start + BLOCK) {
            const ev = scenario.events[e++]
            core.bb_midi(engine, Math.max(0, ev.frame - start), ev.status, ev.d1, ev.d2)
        }
        const t0 = performance.now()
        core.bb_process(engine, BLOCK, left, right)
        total += performance.now() - t0
        if (out) {
            const mem = f32()
            out.set(mem.subarray(left >> 2, (left >> 2) + BLOCK), start)
            out.set(mem.subarray(right >> 2, (right >> 2) + BLOCK), BLOCKS * BLOCK + start)
        }
    }
    return { ms: total / BLOCKS, out }
}

const slug = (name) => name.replace(/[^a-z0-9]+/gi, '-').replace(/^-|-$/g, '').toLowerCase()
const db = (x) => (x > 0 ? `${(20 * Math.log10(x)).toFixed(1)} dB` : '-inf dB')

const maxDiff = (a, b) => {
    let diff = 0
    for (let i = 0; i < a.length; ++i) diff = Math.max(diff, Math.abs(a[i] - b[i]))
    return diff
}
const peakOf = (a) => a.reduce((m, x) => Math.max(m, Math.abs(x)), 0)

// Warm up the JIT once.
await run(module, SCENARIOS[0], false)
if (baseline) await run(baseline, SCENARIOS[0], false)

if (saveDir) mkdirSync(saveDir, { recursive: true })
const blockMs = (BLOCK / RATE) * 1000
const pct = (ms) => `${((ms / blockMs) * 100).toFixed(1)}%`
console.log(`wasm: ${wasmPath}${baselinePath ? `
baseline: ${baselinePath}` : ''}`)
console.log(`${SECONDS} s of ${BLOCK}-frame blocks at ${RATE} Hz, best of ${runs} runs. A block has ${blockMs.toFixed(2)} ms.
`)
const header = ['Scenario']
if (baseline) header.push('before ms / block', 'after ms / block', 'after / before', 'max diff', 'peak')
else header.push('ms / block', '% of block')
if (compareDir) header.push('max diff vs saved', 'peak')
console.log(`| ${header.join(' | ')} |`)
console.log(`|${header.map(() => ' --- ').join('|')}|`)
for (const scenario of SCENARIOS) {
    let best = Infinity
    let bestBefore = Infinity
    let render = null
    let renderBefore = null
    const keep = Boolean(saveDir || compareDir || baseline)
    for (let r = 0; r < runs; ++r) {
        if (baseline) {
            const before = await run(baseline, scenario, keep && r === 0)
            bestBefore = Math.min(bestBefore, before.ms)
            renderBefore ??= before.out
        }
        const { ms, out } = await run(module, scenario, keep && r === 0)
        best = Math.min(best, ms)
        render ??= out
    }
    const row = [scenario.name]
    if (baseline) {
        row.push(bestBefore.toFixed(4), best.toFixed(4), `${((best / bestBefore) * 100).toFixed(0)}%`)
        row.push(db(maxDiff(render, renderBefore)), db(peakOf(renderBefore)))
    } else {
        row.push(best.toFixed(4), pct(best))
    }
    if (saveDir) writeFileSync(join(saveDir, `${slug(scenario.name)}.f32`), Buffer.from(render.buffer))
    if (compareDir) {
        const file = join(compareDir, `${slug(scenario.name)}.f32`)
        if (existsSync(file)) {
            const b = readFileSync(file)
            const before = new Float32Array(b.buffer, b.byteOffset, b.length / 4)
            row.push(db(maxDiff(render, before)), db(peakOf(before)))
        } else {
            row.push('(no file)', '')
        }
    }
    console.log(`| ${row.join(' | ')} |`)
}
