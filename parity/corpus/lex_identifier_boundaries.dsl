// Identifiers that begin with a surface-reference prefix (reference 059a2157a9):
// a surface reference ends at its last digit only when no letter or underscore
// follows it, so `o0_mix`, `s2d`, `mesh0_rot` and `o8_val` lex as one IDENT
// instead of a reference plus a tail. A bare `o8` still fails with L004.
search synth

let o0_mix = 12
let s2d = 3
let mesh0_rot = 4
let o8_val = 16

noise(scaleX: o8_val, seed: s2d).write(o0)

render(o0)
