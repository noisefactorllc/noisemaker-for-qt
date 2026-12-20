search synth, mixer
part p {
  .blendMode(mixAmt: 50, blendTex: media(_id: "photo"))
}
noise().use(p, _id: "a", mixAmt: 25).write(o0)
render(o0)
