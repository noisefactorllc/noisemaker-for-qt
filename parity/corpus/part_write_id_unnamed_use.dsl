search synth, mixer
part p {
  noise().write(o0, _id: "w")
}
use(p)
render(o0)
