search synth, filter, classicNoisedeck
let big = 1 / 0
let tiny = 0 / 0
let neg = -1 / 0
let zero = -0
// loopOffset keeps a finite value: a non-finite loopOffset reaches the
// reference's compile-time LOOP_OFFSET define (the int has no range clamp),
// and the reference program then fails GLSL compilation, so no golden exists.
noise(scaleX: big, speed: tiny).write(o0)
noise(scaleX: osc(min: tiny)).adjust(brightness: big).write(o1)
cellNoise(shape: neg, seed: zero).write(o2)
solid(color: big).write(o3)
noise(scaleX: midi(channel: big)).write(o4)
noise(scaleX: audio(band: low, channel: big)).write(o5)
noise(scaleX: 0 / 0).write(o6)
render(o6)
