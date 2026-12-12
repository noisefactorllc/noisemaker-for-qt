"""Read the pinned hash vectors back from the native GLSL shader path."""

import json
import os
import struct
import subprocess
import tempfile
import shutil
from pathlib import Path

from PIL import Image


def expressions(vectors):
    def vector(values, kind):
        prefix = {"u32": "u", "i32": "i", "f32": ""}[kind]
        components = (f"{v}u" if kind == "u32" else str(v) for v in values)
        return f"{prefix}vec{len(values)}(" + ", ".join(components) + ")"

    for row in vectors["hash_u32"]:
        call = f'nm_hash_u32({row["input"]}u)'
        yield call, row["output"]
        yield f"floatBitsToUint(nm_hash_to_unorm({call}))", struct.unpack("<I", struct.pack("<f", row["unorm"]))[0]
    for name in ("hash_uvec2", "hash_uvec3", "hash_uvec4", "pcg3d"):
        for row in vectors[name]:
            call = f'nm_{name}({vector(row["input"], "u32")})'
            if name == "pcg3d":
                for component, value in zip("xyz", row["output"], strict=True):
                    yield f"{call}.{component}", value
            else:
                yield call, row["output"]
    for size, lattice in [(2, "lattice_floor2"), (3, "lattice_ivec3")]:
        for row in vectors[f"cell_hash{size}"]:
            yield f'nm_cell_hash{size}({vector(row["cell"], "i32")}, {row["seed"]}u)', row["output"]
        for row in vectors[lattice]:
            cell = f'nm_lattice_ivec{size}({vector(row["coord"], "f32")})'
            yield f'nm_cell_hash{size}({cell}, {row["seed"]}u)', row["output"]
    for row in vectors["seed_u32"]:
        yield f'nm_seed_u32(int({row["input"] & 0xffffffff}u))', row["output"]
    for row in vectors["rand_u32"]:
        yield f'nm_rand_u32({row["seed"]}u, {row["index"]}u)', row["output"]
    for row in vectors["rand_f32"]:
        yield f'floatBitsToUint(nm_rand_f32({row["seed"]}u, {row["index"]}u))', row["f32_bits"]
    for row in vectors["lattice_i32"]:
        yield f'uint(nm_lattice_i32(float({row["input"]})))', row["u32_bits"]


def check_hash(renderer, reference):
    vectors = json.loads((reference / "shaders/tests/fixtures/w25/hash-bitexact.json").read_bytes())
    probes = list(expressions(vectors))
    cases = "\n".join(f"case {i}: h = {call}; break;" for i, (call, _) in enumerate(probes))
    shader = """#version 300 es
precision highp float;
precision highp int;
#include "shared/hash.glsl"
out vec4 fragColor;
void main() {
    uint h = 0u;
    switch (int(gl_FragCoord.x)) {
""" + cases + """
    }
    fragColor = vec4((uvec4(h) >> uvec4(0,8,16,24)) & 255u) / 255.0;
}
"""
    graph = {"renderSurface": "o0", "passes": [{
        "id": "node_0_hash", "passType": "effect", "namespace": "test", "func": "hash",
        "progName": "hash", "program": "node_0_hash", "outputs": {"color": "global_o0"},
    }]}
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        effect = root / "shaders/effects/test/hash"
        effect.mkdir(parents=True)
        shared = root / "shaders/shared"
        shared.mkdir()
        shutil.copyfile(Path(__file__).resolve().parents[1] / "qt/noisemaker/shaders/shared/hash.glsl",
                        shared / "hash.glsl")
        (effect / "hash.frag").write_text(shader)
        (root / "graph.json").write_text(json.dumps(graph))
        subprocess.run([renderer, "--graph", root / "graph.json", "--size", f"{len(probes)}x1",
                        "--out", root / "result.png"], env={**os.environ, "NOISEMAKER_QT_DATA_ROOT": directory},
                       check=True)
        pixels = Image.open(root / "result.png").convert("RGBA")
        values = struct.unpack(f"<{len(probes)}I", pixels.tobytes())
        for (call, expected), actual in zip(probes, values, strict=True):
            if actual != expected:
                raise ValueError(f"{call}: expected {expected:#010x}, rendered {actual:#010x}")
    print(f"GLSL hash: {len(probes)} bit-exact results")


if __name__ == "__main__":
    check_hash(os.environ["NM_RENDER"], Path(os.environ["NM_REFERENCE_ROOT"]))
