search synth, mixer
part inner {
  .blendMode(blendTex: media(_id: "in"))
}
part outer {
  noise().use(inner, _id: "mid")
}
noise().use(outer, _id: "a").use(outer, _id: "b").write(o0)
render(o0)
