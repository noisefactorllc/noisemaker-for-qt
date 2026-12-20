search synth, mixer
part p {
  let g = media(_id: "photo")
  noise().blendMode(blendTex: g).blendMode(blendTex: g)
}
noise().use(p, _id: "a").use(p, _id: "b").write(o0)
render(o0)
