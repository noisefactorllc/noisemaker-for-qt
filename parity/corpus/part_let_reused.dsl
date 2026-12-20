search synth, mixer
part p {
  let g = media(_id: "photo")
  noise().blendMode(blendTex: g).blendMode(blendTex: g)
}
noise().use(p, _id: "a").write(o0)
render(o0)
