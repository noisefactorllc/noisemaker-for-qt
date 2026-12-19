// palette-expansion.js expandPalette expands only an integer index: a
// fractional index yields no palette vectors, so the pass keeps the plain
// vec3 defaults instead of truncating to the palette below it.
search classicNoisedeck

noise(palette: 3.7).write(o0)
noise(palette: 3).write(o1)
noise(palette: 1 / 0).write(o2)

render(o0)
