search synth, mixer
part p {
  .blendMode(blendTex: media(_id: "photo"))
}
noise().use(p, _id: "use_2").use(p, _id: "use_2").write(o0)
render(o0)
