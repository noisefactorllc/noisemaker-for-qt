search synth, mixer
part inner {
  .blendMode(blendTex: g)
}
part outer {
  let g = media(_id: "photo")
  noise().use(inner, _id: "m1").use(inner, _id: "m2")
}
noise().use(outer, _id: "a").write(o0)
render(o0)
