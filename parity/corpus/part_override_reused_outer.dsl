search synth, mixer
part inner {
  let x = media(_id: "own")
  .blendMode(blendTex: x)
}
part outer {
  let g = media(_id: "photo")
  noise().use(inner, _id: "m1", x: g).use(inner, _id: "m2", x: g)
}
noise().use(outer, _id: "a").use(outer, _id: "b").write(o0)
render(o0)
