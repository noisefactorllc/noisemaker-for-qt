search synth, mixer
part p {
  .blendMode(blendTex: media(_id: "photo"))
}
noise().use(p).use(p).write(o0)
render(o0)
