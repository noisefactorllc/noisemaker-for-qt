search synth, mixer
part p {
  .blendMode(blendTex: media(_id: 123))
}
noise().use(p).write(o0)
render(o0)
