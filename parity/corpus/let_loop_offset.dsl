search synth

let big = 1 / 0
let tiny = 0 / 0
let neg = -1 / 0
let zero = -0

noise(scaleX: big, speed: tiny, loopOffset: neg).write(o0)
noise(scaleX: big, speed: tiny, loopOffset: 40).write(o1)

render(o0)
