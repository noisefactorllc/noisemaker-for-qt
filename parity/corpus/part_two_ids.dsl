search synth, mixer
part p {
  .blendMode(blendTex: media(_id: "one"))
  .blendMode(blendTex: media(_id: "two"))
}
noise().use(p, _id: "u1").use(p, _id: "u2").write(o0)
render(o0)
