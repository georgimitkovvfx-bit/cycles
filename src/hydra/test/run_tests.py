# SPDX-FileCopyrightText: 2026 Blender Foundation
#
# SPDX-License-Identifier: Apache-2.0

"""Render tests of the Hydra delegate through cycles_usd_render (no host application needed).

Each test renders a small USD stage and checks a number known from physics, from the colour space maths, or from
Karma (the reference renderer in Houdini): a dome's radiance, textures' colour spaces, MaterialX, light and shadow
links, implicit shapes and stage units, curves of USD's bases. Run by ctest (src/app/CMakeLists.txt) after `make`,
or by hand:

    lib/linux_x64/python/bin/python3.13 src/hydra/test/run_tests.py --renderer install/cycles_usd_render \\
        [--device CPU|CUDA] [--keep <folder>] [test names]

Needs OpenImageIO's and numpy's Python modules: those of the precompiled libraries (--lib, default <repo>/lib/<platform>).
"""

import argparse
import os
import signal
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]

HEADER = """#usda 1.0
(
    defaultPrim = "world"
    upAxis = "Z"
    metersPerUnit = %s
)
"""

PLANE = """def Xform "world"
{
    def Mesh "plane" (prepend apiSchemas = ["MaterialBindingAPI"])
    {
        point3f[] points = [(-500,-500,0),(500,-500,0),(500,500,0),(-500,500,0)]
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0,1,2,3]
        texCoord2f[] primvars:st = [(0,0),(1,0),(1,1),(0,1)] (interpolation = "vertex")
        normal3f[] normals = [(0,0,1),(0,0,1),(0,0,1),(0,0,1)] (interpolation = "vertex")
        rel material:binding = </world/mat>
    }
    def Material "mat"
    {
%(material)s
    }
    def DomeLight "sky"
    {
        float inputs:intensity = 1
    }
    def Camera "cam"
    {
        float focalLength = 50
        float horizontalAperture = 36
        float verticalAperture = 36
        float2 clippingRange = (0.1, 100)
        double3 xformOp:translate = (0, 0, 10)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
}
"""

PREVIEW = """        token outputs:surface.connect = </world/mat/surface.outputs:surface>
        def Shader "surface"
        {
            uniform token info:id = "UsdPreviewSurface"
            %(diffuse)s
            float inputs:roughness = 1
            int inputs:useSpecularWorkflow = 1
            color3f inputs:specularColor = (0, 0, 0)
            token outputs:surface
        }
        def Shader "texture"
        {
            uniform token info:id = "UsdUVTexture"
            asset inputs:file = @./grey128.png@
            %(color_space)s
            float2 inputs:st.connect = </world/mat/st.outputs:result>
            float3 outputs:rgb
        }
        def Shader "st"
        {
            uniform token info:id = "UsdPrimvarReader_float2"
            token inputs:varname = "st"
            float2 outputs:result
        }"""

MATERIALX = """        token outputs:mtlx:surface.connect = </world/mat/pbr.outputs:out>
        token outputs:surface.connect = </world/mat/preview.outputs:surface>
        def Shader "pbr"
        {
            uniform token info:id = "ND_open_pbr_surface_surfaceshader"
            %(base_color)s
            %(normal)s
            float inputs:specular_weight = 0
            token outputs:out
        }
        def Shader "bump"
        {
            uniform token info:id = "ND_bump_vector3"
            float inputs:height = 0.3
            float inputs:scale = 2
            vector3f outputs:out
        }
        def Shader "image"
        {
            uniform token info:id = "ND_image_color3"
            asset inputs:file = @./grey128.png@ (colorSpace = "srgb_texture")
            color3f outputs:out
        }
        def Shader "double"
        {
            uniform token info:id = "ND_multiply_color3FA"
            color3f inputs:in1.connect = </world/mat/image.outputs:out>
            float inputs:in2 = 2
            color3f outputs:out
        }
        def Shader "preview"
        {
            uniform token info:id = "UsdPreviewSurface"
            color3f inputs:diffuseColor = (0.05, 0.05, 0.05)
            token outputs:surface
        }"""


def box(name: str, x: float, y: float, z: float, sx: float, sy: float, sz: float) -> str:
    """A mesh box with flat faces (every face its own corners)."""
    corners = [(-1, -1, -1), (1, -1, -1), (1, 1, -1), (-1, 1, -1), (-1, -1, 1), (1, -1, 1), (1, 1, 1), (-1, 1, 1)]
    faces = [[0, 3, 2, 1], [4, 5, 6, 7], [0, 1, 5, 4], [1, 2, 6, 5], [2, 3, 7, 6], [3, 0, 4, 7]]
    points = ", ".join(f"({x + c[0] * sx:g}, {y + c[1] * sy:g}, {z + c[2] * sz:g})"
                       for face in faces for i in face for c in [corners[i]])
    return f"""    def Mesh "{name}"
    {{
        point3f[] points = [{points}]
        int[] faceVertexCounts = [4, 4, 4, 4, 4, 4]
        int[] faceVertexIndices = [{", ".join(str(i) for i in range(24))}]
        uniform token subdivisionScheme = "none"
    }}
"""


def look_at(eye, target) -> str:
    """A camera transform (row-major, USD's) looking from eye at target, Z up."""
    import numpy as np

    eye, target = np.array(eye, float), np.array(target, float)
    back = eye - target
    back /= np.linalg.norm(back)
    right = np.cross([0, 0, 1], back)
    right /= np.linalg.norm(right)
    up = np.cross(back, right)
    rows = [(*right, 0), (*up, 0), (*back, 0), (*eye, 1)]
    return "(" + ", ".join("(" + ", ".join(f"{v:.9g}" for v in row) + ")" for row in rows) + ")"


def camera(focal: float, eye, target, aperture=(36, 20.25)) -> str:
    return f"""    def Camera "cam"
    {{
        float focalLength = {focal}
        float horizontalAperture = {aperture[0]}
        float verticalAperture = {aperture[1]}
        matrix4d xformOp:transform = {look_at(eye, target)}
        uniform token[] xformOpOrder = ["xformOp:transform"]
    }}
"""


def linked_cubes(link: str, floor: bool) -> str:
    """Two cubes (on a floor) under one sphere light. link: "" (lights all), "light" (lights the left cube only) or
    "shadow" (only the left cube casts its shadow)."""
    if link:
        name = "lightLink" if link == "light" else "shadowLink"
        metadata = f' (\n        prepend apiSchemas = ["CollectionAPI:{name}"]\n    )'
        collection = (f"        uniform bool collection:{name}:includeRoot = 0\n"
                      f"        rel collection:{name}:includes = </world/left>\n")
    else:
        metadata = collection = ""
    lamp = f"""    def SphereLight "lamp"{metadata}
    {{
        float inputs:intensity = 2000
        float inputs:radius = 0.2
        double3 xformOp:translate = (0, -1, 6)
        uniform token[] xformOpOrder = ["xformOp:translate"]
{collection}    }}
"""
    body = box("left", -2.5, 0, 1, 1, 1, 1) + box("right", 2.5, 0, 1, 1, 1, 1)
    if floor:
        body += box("floor", 0, 0, -0.05, 8, 8, 0.05)
    return HEADER % 1 + 'def Xform "world"\n{\n' + camera(35, (0, -12, 3), (0, 0, 0.5)) + lamp + body + "}\n"


def lit_cube(meters: float, implicit: bool, lit: bool = True) -> str:
    """A 2-unit cube seen from a corner, lit by a 0.5-unit sphere light: the same picture in any unit."""
    body = camera(50, (6, -6, 4.5), (0, 0, 0))
    if lit:
        body += """    def SphereLight "lamp"
    {
        float inputs:intensity = 3000
        float inputs:radius = 0.5
        double3 xformOp:translate = (3, -8, 7)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
"""
    if implicit:
        body += '    def Cube "box"\n    {\n        double size = 2\n    }\n'
    else:
        body += box("box", 0, 0, 0, 1, 1, 1)
    return HEADER % meters + 'def Xform "world"\n{\n' + body + "}\n"


CURVES = """def Xform "world"
{
    def DomeLight "sky"
    {
    }
    def Camera "cam"
    {
        float focalLength = 35
        float horizontalAperture = 36
        float verticalAperture = 20.25
        double3 xformOp:translate = (0, 0, 12)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
    def BasisCurves "cubic"
    {
        uniform token type = "cubic"
        uniform token basis = "catmullRom"
        int[] curveVertexCounts = [4]
        point3f[] points = [(-4, 3, 0), (-1, 3.5, 0), (1, 2.5, 0), (4, 3, 0)]
        float[] widths = [0.3] (interpolation = "constant")
    }
}
"""


class Renderer:
    def __init__(self, path: str, device: str, folder: Path, lib: Path):
        self.path, self.device, self.folder, self.lib = path, device, folder, lib
        sys.path.insert(0, str(lib / "openimageio" / "lib" / f"python{sys.version_info.major}.{sys.version_info.minor}"
                               / "site-packages"))
        import OpenImageIO  # noqa: F401  (fails early with a clear message)

        grey = b"".join(b"\x00" + bytes([128] * 48) for _ in range(16))

        def chunk(kind: bytes, data: bytes) -> bytes:
            return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)

        (folder / "grey128.png").write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 16, 16, 8, 2, 0, 0, 0))
                                            + chunk(b"IDAT", zlib.compress(grey)) + chunk(b"IEND", b""))

    def __call__(self, name: str, usda: str, size=(48, 48), samples=32, camera_path="/world/cam", channel="",
                 extra=(), frames="1"):
        """Linear RGB pixels (rows top down) of the stage, of the last of ``frames`` (one session renders them all); with ``channel`` (as "Depth.Z"), that channel of the
        multilayer EXR the stage's RenderVars ask for."""
        import numpy as np
        import OpenImageIO as oiio

        usd = self.folder / f"{name}.usda"
        usd.write_text(usda)
        command = [self.path, str(usd), str(self.folder / f"{name}.####.exr"), "--frames", frames,
                   "--resolution", f"{size[0]}x{size[1]}", "--samples", str(samples), "--camera", camera_path,
                   "--device", self.device, *extra]
        result = subprocess.run(command, capture_output=True, text=True, timeout=600, check=False)
        self.output, self.errors = result.stdout, result.stderr
        image = self.folder / f"{name}.{int(frames.split('-')[-1]):04d}.exr"
        if not image.is_file():
            raise AssertionError(f"{name}: no image\n{result.stdout[-2000:]}\n{result.stderr[-2000:]}")
        buffer = oiio.ImageBuf(str(image))
        pixels = np.asarray(buffer.get_pixels(oiio.FLOAT))
        if channel:
            names = list(buffer.spec().channelnames)
            found = [i for i, n in enumerate(names) if n == channel or n.endswith("." + channel)]
            if not found:
                raise AssertionError(f"{name}: no {channel} channel in {names}")
            return pixels[..., found[0]]
        return pixels[..., :3]


def middle(pixels) -> float:
    n = pixels.shape[0]
    return float(pixels[n // 3: 2 * n // 3, n // 3: 2 * n // 3].mean())


def plane(material: str) -> str:
    return HEADER % 1 + PLANE % {"material": material}


def test_dome_radiance(render):
    """A 0.5 albedo plane under a white dome of intensity 1 reflects 0.5 (the dome's intensity is its radiance)."""
    value = middle(render("dome", plane(PREVIEW % {"diffuse": "color3f inputs:diffuseColor = (0.5, 0.5, 0.5)",
                                                     "color_space": ""})))
    assert abs(value - 0.5) < 0.03, value


def test_texture_colour_spaces(render):
    """sRGB 128 decodes to 0.214 (sRGB, and auto for 8-bit files); raw keeps 0.5."""
    textured = "color3f inputs:diffuseColor.connect = </world/mat/texture.outputs:rgb>"
    values = {space: middle(render(f"texture_{space}", plane(PREVIEW % {
        "diffuse": textured, "color_space": f'token inputs:sourceColorSpace = "{space}"' if space != "auto" else ""})))
        for space in ("sRGB", "auto", "raw")}
    assert abs(values["sRGB"] - 0.214) < 0.03 and abs(values["auto"] - 0.214) < 0.03, values
    assert abs(values["raw"] - 0.5) < 0.03, values


def test_materialx(render):
    """OpenPBR with a 0.5 base colour reflects 0.5 (its preview surface, 0.05, must not be used); an sRGB image × 2
    feeding the base colour gives 0.428 (a relative file path, resolved)."""
    flat = middle(render("mtlx_flat", plane(MATERIALX % {"base_color": "color3f inputs:base_color = (0.5, 0.5, 0.5)",
                                                         "normal": ""})))
    image = middle(render("mtlx_image", plane(MATERIALX % {
        "base_color": "color3f inputs:base_color.connect = </world/mat/double.outputs:out>", "normal": ""})))
    assert abs(flat - 0.5) < 0.03, flat
    assert abs(image - 0.428) < 0.03, image


def test_materialx_relative_image_keeps_its_colour_space(render):
    """A colour image at a relative path keeps its colorSpace when its path is resolved (it was dropped: a normal map
    marked raw was decoded as sRGB, USD Nodes' plant assets). Shown unlit: raw 128 is 0.502, sRGB 128 would be 0.214."""
    shaders = mtlx_node("img", "ND_image_color3", "asset inputs:file = @./grey128.png@ (colorSpace = \"raw\")", "color3")
    value = float(render("mtlx_relative_raw", plane(unlit(shaders, "/world/mat/img.outputs:out", "color3")))
                  [16:32, 16:32, 0].mean())
    assert abs(value - 0.502) < 0.01, value


def test_materialx_shader_named_as_material(render):
    """A surface shader named as its material (usdMtlx's looks: Materials/Bishop_B/Bishop_B, MaterialX's chess set):
    HdMtlx names the material node after the shader and renames the shader, the material node was taken for the
    shader (no shader graph). The OpenPBR of a 0.5 base colour reflects 0.5."""
    material = MATERIALX.replace("/world/mat/pbr.", "/world/mat/mat.").replace('def Shader "pbr"', 'def Shader "mat"')
    value = middle(render("mtlx_same_name", plane(material % {
        "base_color": "color3f inputs:base_color = (0.5, 0.5, 0.5)", "normal": ""})))
    assert abs(value - 0.5) < 0.03, value


def test_materialx_bump(render):
    """MaterialX's bump (heighttonormal into normalmap) of a constant height leaves a flat plane as it is: 0.5 under
    the dome, as without it. Cycles' Bump node's world space normal decoded again as a tangent space color tilted the
    normal: bumped surfaces rendered nearly black."""
    value = middle(render("mtlx_bump", plane(MATERIALX % {
        "base_color": "color3f inputs:base_color = (0.5, 0.5, 0.5)",
        "normal": "vector3f inputs:geometry_normal.connect = </world/mat/bump.outputs:out>"})))
    assert abs(value - 0.5) < 0.03, value


def unlit(shaders: str, value: str, kind: str = "float") -> str:
    """A material showing a MaterialX value (``value``: the output's path) as unlit emission: the picture is the
    value, whatever the lights (a float or vector through a convert node)."""
    sdf = {"float": "float", "vector2": "float2", "vector3": "vector3f", "vector4": "float4", "color3": "color3f"}
    convert = "" if kind == "color3" else f"""
        def Shader "convert"
        {{
            uniform token info:id = "ND_convert_{kind}_color3"
            {sdf[kind]} inputs:in.connect = <{value}>
            color3f outputs:out
        }}"""
    shown = value if kind == "color3" else "/world/mat/convert.outputs:out"
    return f"""        token outputs:mtlx:surface.connect = </world/mat/unlit.outputs:out>
{shaders}{convert}
        def Shader "unlit"
        {{
            uniform token info:id = "ND_surface_unlit"
            color3f inputs:emission_color.connect = <{shown}>
            token outputs:out
        }}"""


def mtlx_node(name: str, node_id: str, inputs: str, kind: str = "float") -> str:
    sdf = {"float": "float", "vector2": "float2", "vector3": "vector3f", "vector4": "float4", "color3": "color3f",
           "matrix33": "matrix3d", "edf": "token"}
    return f"""
        def Shader "{name}"
        {{
            uniform token info:id = "{node_id}"
            {inputs}
            {sdf[kind]} outputs:out
        }}"""


def test_materialx_values(render):
    """MaterialX nodes whose translation disagreed with MaterialX's own OSL and with Karma (materialx_coverage.py):
    top and bottom of ramptb / splittb (MaterialX's top is at v = 0), vector4 dot products, lengths and normalize with
    their fourth component, facingratio's default view direction (1 facing the camera), tiledcircles (a vector2's Z
    of uv * 2 - 1 was -1 and moved every circle out: black), roughness_anisotropy as pbrlib defines it (it was
    isotropic), tangent and bitangent along the UV map (Cycles' geometry tangent is radial), a missing primvar's
    default (Cycles' Attribute node gave 0)."""
    ramp = 'float inputs:valuet = 0.2\n            float inputs:valueb = 0.6\n            float2 inputs:texcoord = (0.5, 0.25)'
    vec4 = "float4 inputs:in1 = (0.1, 0.2, 0.2, 0.4)\n            float4 inputs:in2 = (0.1, 0.2, 0.2, 0.4)"
    cases = {
        # mix(valuet, valueb, v): 0.2 + 0.25 * 0.4
        "ramptb": (mtlx_node("n", "ND_ramptb_float", ramp), "/world/mat/n.outputs:out", "float", 0.3),
        # v = 0.25 below the center 0.5: valuet
        "splittb": (mtlx_node("n", "ND_splittb_float", ramp), "/world/mat/n.outputs:out", "float", 0.2),
        "dotproduct": (mtlx_node("n", "ND_dotproduct_vector4", vec4), "/world/mat/n.outputs:out", "float", 0.25),
        "magnitude": (mtlx_node("n", "ND_magnitude_vector4", vec4.split("\n")[0].replace("in1", "in")),
                      "/world/mat/n.outputs:out", "float", 0.5),
        # (0.1, 0.2, 0.2, 0.4) / 0.5: its X
        "normalize": (mtlx_node("n", "ND_normalize_vector4", vec4.split("\n")[0].replace("in1", "in"), "vector4"),
                      "/world/mat/n.outputs:out", "vector4", 0.2),
        "facingratio": (mtlx_node("n", "ND_facingratio_float", ""), "/world/mat/n.outputs:out", "float", 1.0),
        # alpha 0.25 / sqrt(0.5), its X (the Y, 0.25 * sqrt(0.5), below)
        "roughness_anisotropy": (mtlx_node("n", "ND_roughness_anisotropy", "float inputs:roughness = 0.5\n"
                                           "            float inputs:anisotropy = 0.5", "vector2"),
                                 "/world/mat/n.outputs:out", "vector2", 0.3536),
        # The plane's U runs along +X: MaterialX's tangent (Cycles' radial one was about (0.25, 0.97, 0))
        "tangent": (mtlx_node("n", "ND_tangent_vector3", "", "vector3"), "/world/mat/n.outputs:out", "vector3", 1.0),
        # A primvar the plane does not have: the default (it was 0); UsdPrimvarReader's fallback (a geompropvalue)
        "missing_primvar": (mtlx_node("n", "ND_geompropvalue_float", 'string inputs:geomprop = "nothere"\n'
                                      "            float inputs:default = 0.42"), "/world/mat/n.outputs:out", "float", 0.42),
        "reader_fallback": (mtlx_node("n", "ND_UsdPrimvarReader_vector2", 'string inputs:varname = "nothere"\n'
                                      "            float2 inputs:fallback = (0.3, 0.7)", "vector2"),
                            "/world/mat/n.outputs:out", "vector2", 0.3),
        # A primvar it has is read, not its default: st's U in the middle
        "present_primvar": (mtlx_node("n", "ND_geompropvalue_vector2", 'string inputs:geomprop = "st"\n'
                                      "            float2 inputs:default = (0.9, 0.9)", "vector2"),
                            "/world/mat/n.outputs:out", "vector2", 0.5),
        "tiledcircles": (mtlx_node("n", "ND_tiledcircles_color3", "", "color3"), "/world/mat/n.outputs:out", "color3",
                         1.0),
    }
    # Second components: (name, case, channel, expected)
    others = [("roughness_anisotropy_y", "roughness_anisotropy", 1, 0.1768), ("bitangent", "bitangent", 1, 1.0)]
    cases["bitangent"] = (mtlx_node("n", "ND_bitangent_vector3", "", "vector3"), "/world/mat/n.outputs:out", "vector3",
                          0.0)
    values, pixels = {}, {}
    for name, (shaders, value, kind, expected) in cases.items():
        pixels[name] = render(f"mtlx_value_{name}", plane(unlit(shaders, value, kind)))
        values[name] = (float(pixels[name][16:32, 16:32, 0].mean()), expected)
    for name, case, channel, expected in others:
        values[name] = (float(pixels[case][16:32, 16:32, channel].mean()), expected)
    wrong = {name: v for name, v in values.items() if abs(v[0] - v[1]) > 0.01}
    assert not wrong, f"(got, expected): {wrong}"


def test_materialx_matrices(render):
    """MaterialX's matrices (the translator had none: matrix math, transformmatrix and cmlib's colour-space
    conversions rendered black). MaterialX multiplies row vectors, out_j = sum_i in_i m_ij, the last row translating:
    a column-vector reading gives other numbers in every case below."""
    m33 = "matrix3d inputs:mat = ((1, 2, 0), (0, 1, 0), (0, 0, 1))"
    cases = {
        # y = 0.1 * 2 + 0.2 * 1 (columns would give 0.2)
        "transform33": (mtlx_node("n", "ND_transformmatrix_vector3", "vector3f inputs:in = (0.1, 0.2, 0.3)\n"
                                  f"            {m33}", "vector3"), "vector3", 1, 0.4),
        # A point: z = 0.3 + 0.25 from the fourth row
        "transform34": (mtlx_node("n", "ND_transformmatrix_vector3M4", "vector3f inputs:in = (0.1, 0.2, 0.3)\n"
                                  "            matrix4d inputs:mat = ((1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), "
                                  "(0, 0, 0.25, 1))", "vector3"), "vector3", 2, 0.55),
        "determinant": (mtlx_node("n", "ND_determinant_matrix33",
                                  "matrix3d inputs:in = ((2, 0, 0), (0, 3, 0), (1, 1, 0.1))"), "float", 0, 0.6),
        # inverse(diag(2, 4, 5)) * (1, 1, 1): its Y
        "invert": (mtlx_node("i", "ND_invertmatrix_matrix33",
                             "matrix3d inputs:in = ((2, 0, 0), (0, 4, 0), (0, 0, 5))", "matrix33")
                   + mtlx_node("n", "ND_transformmatrix_vector3", "vector3f inputs:in = (1, 1, 1)\n"
                               "            matrix3d inputs:mat.connect = </world/mat/i.outputs:out>", "vector3"),
                   "vector3", 1, 0.25),
        # ACEScg green in linear Rec.709: the matrix's second row, its green 1.1408
        "acescg": (mtlx_node("n", "ND_acescg_to_lin_rec709_color3", "color3f inputs:in = (0, 1, 0)", "color3"),
                   "color3", 1, 1.1408),
    }
    values = {}
    for name, (shaders, kind, channel, expected) in cases.items():
        pixels = render(f"mtlx_matrix_{name}", plane(unlit(shaders, "/world/mat/n.outputs:out", kind)))
        values[name] = (float(pixels[16:32, 16:32, channel].mean()), expected)
    wrong = {name: v for name, v in values.items() if abs(v[0] - v[1]) > 0.01}
    assert not wrong, f"(got, expected): {wrong}"


def test_materialx_edfs_and_artistic_ior(render):
    """The MaterialX nodes the translator did not support (they rendered black): generalized_schlick_edf (color0
    facing the viewer, color90 at grazing angles), conical_edf (light only inside its cone around its normal),
    an EDF multiplied by a colour (exactly: it was the colour's average), artistic_ior (Gulbrandsen's complex IOR:
    reflectivity 0.5 and edge colour 0.5 make an IOR of 3.0809)."""
    def emitting(edf: str) -> str:
        return """        token outputs:mtlx:surface.connect = </world/mat/s.outputs:out>""" + edf + """
        def Shader "s"
        {
            uniform token info:id = "ND_surface"
            token inputs:edf.connect = </world/mat/n.outputs:out>
            token outputs:out
        }"""

    uniform = '\n        def Shader "u"\n        {\n            uniform token info:id = "ND_uniform_edf"\n' \
              '            color3f inputs:color = (1, 1, 1)\n            token outputs:out\n        }'
    tilted = "vector3f inputs:normal = (0.9397, 0, 0.3420)"  # 70 degrees from the view (64-76 over the pixels read)
    cases = {
        "schlick": (emitting(uniform + mtlx_node("n", "ND_generalized_schlick_edf", "color3f inputs:color0 = (0.2, 0.2, 0.2)"
                                                 "\n            color3f inputs:color90 = (1, 1, 1)\n"
                                                 "            token inputs:base.connect = </world/mat/u.outputs:out>",
                                                 "edf")), 0, 0.2),
        "multiply": (emitting(uniform + mtlx_node("n", "ND_multiply_edfC", "token inputs:in1.connect = </world/mat/u.outputs:out>"
                                                  "\n            color3f inputs:in2 = (0.2, 0.5, 0.8)", "edf")), 0, 0.2),
        "cone_outside": (emitting(mtlx_node("n", "ND_conical_edf", f"{tilted}\n            float inputs:inner_angle = 30",
                                            "edf")), 0, 0.0),
        "cone_inside": (emitting(mtlx_node("n", "ND_conical_edf", f"{tilted}\n            float inputs:inner_angle = 85",
                                           "edf")), 0, 1.0),
        "artistic_ior": (unlit(mtlx_node("n", "ND_artistic_ior", "color3f inputs:reflectivity = (0.5, 0.5, 0.5)\n"
                                         "            color3f inputs:edge_color = (0.5, 0.5, 0.5)\n"
                                         "            vector3f outputs:ior", "vector3"),
                               "/world/mat/n.outputs:ior", "vector3"), 0, 3.0809),
    }
    values = {}
    for name, (material, channel, expected) in cases.items():
        pixels = render(f"mtlx_edf_{name}", plane(material))
        values[name] = (float(pixels[16:32, 16:32, channel].mean()), expected)
    wrong = {name: v for name, v in values.items() if abs(v[0] - v[1]) > 0.01 + 0.01 * v[1]}
    assert not wrong, f"(got, expected): {wrong}"


def test_materialx_layering_conserves_energy(render):
    """MaterialX's layer as its GLSL (Storm) layers: the base under the top's throughput, 1 - the top's directional
    albedo. A white furnace: a clear coat (dielectric, IOR 3, so 25 % reflection head-on) over a white diffuse base,
    under a uniform white dome, reflects all of the light, 1 (the translator added the layers: 1.25 head-on).
    A metal over the white base lets nothing through: the metal alone (below 1; the sum was the metal + 1). Lama's
    dielectric (a reflection over a transmission over its interior) layered over the white base: its transmission goes
    into the base, so the furnace stays near 1 (0.96: MaterialX's GLSL counts the coat's throughput twice); the
    transmission through the plane was added too (about 2)."""
    def surface(shaders: str, layer_id: str, top_input: str, base_input: str) -> str:
        return f"""        token outputs:mtlx:surface.connect = </world/mat/s.outputs:out>{shaders}
        def Shader "l"
        {{
            uniform token info:id = "{layer_id}"
            token inputs:{top_input}.connect = </world/mat/top.outputs:out>
            token inputs:{base_input}.connect = </world/mat/base.outputs:out>
            token outputs:out
        }}
        def Shader "s"
        {{
            uniform token info:id = "ND_surface"
            token inputs:bsdf.connect = </world/mat/l.outputs:out>
            token outputs:out
        }}"""

    def layered(top: str, base: str) -> str:
        return surface(top + base, "ND_layer_bsdf", "top", "base")

    coat = mtlx_node("top", "ND_dielectric_bsdf", "float inputs:ior = 3\n            float2 inputs:roughness = (0.05, 0.05)",
                     "edf")
    white = mtlx_node("base", "ND_oren_nayar_diffuse_bsdf", "color3f inputs:color = (1, 1, 1)\n"
                      "            float inputs:roughness = 0", "edf")
    metal = mtlx_node("top", "ND_conductor_bsdf", "float2 inputs:roughness = (0.05, 0.05)", "edf")
    lama = mtlx_node("top", "ND_lama_dielectric", "", "edf")
    furnace = middle(render("mtlx_layer_furnace", plane(layered(coat, white))))
    metal_over_white = middle(render("mtlx_layer_metal", plane(layered(metal, white))))
    lama_furnace = middle(render("mtlx_layer_lama", plane(surface(lama + white, "ND_lama_layer_bsdf", "materialTop",
                                                                  "materialBase"))))
    assert abs(furnace - 1.0) < 0.03, furnace
    assert 0.3 < metal_over_white < 1.0, metal_over_white
    assert 0.9 < lama_furnace < 1.03, lama_furnace


def test_materialx_sheen_is_conty_kulla(render):
    """MaterialX's default sheen is Conty-Kulla's (Karma's, Storm's); Cycles' sheen is Zeltner's, which fades out at low
    roughness. The translator gives Cycles' sheen the roughness of the same average albedo and scales its colour by
    the ratio of the two directional albedos: a white sheen of roughness 0.3 facing the camera under a white dome
    reflects Conty-Kulla's 0.052 head-on (Zeltner's: 0.002, Karma's render 7 times brighter than ours); glTF's sheen
    of perceptual roughness sqrt(0.3) the same."""
    material = """        token outputs:mtlx:surface.connect = </world/mat/s.outputs:out>
        def Shader "sheen"
        {
            uniform token info:id = "ND_sheen_bsdf"
            color3f inputs:color = (1, 1, 1)
            float inputs:roughness = 0.3
            token outputs:out
        }
        def Shader "s"
        {
            uniform token info:id = "ND_surface"
            token inputs:bsdf.connect = </world/mat/sheen.outputs:out>
            token outputs:out
        }"""
    value = middle(render("mtlx_sheen", plane(material), samples=128))
    assert abs(value - 0.052) < 0.01, value
    # glTF's sheen roughness is perceptual, squared for the sheen (MaterialX's graph): sqrt(0.3) reflects the same
    # (unsquared: 0.099, 11 % brighter than Karma on a sphere).
    gltf = """        token outputs:mtlx:surface.connect = </world/mat/gltf.outputs:out>
        def Shader "gltf"
        {
            uniform token info:id = "ND_gltf_pbr_surfaceshader"
            color3f inputs:base_color = (0, 0, 0)
            float inputs:metallic = 0
            float inputs:specular = 0
            color3f inputs:sheen_color = (1, 1, 1)
            float inputs:sheen_roughness = 0.5477
            token outputs:out
        }"""
    gltf_value = middle(render("mtlx_gltf_sheen", plane(gltf), samples=128))
    assert abs(gltf_value - 0.052) < 0.01, gltf_value


def test_materialx_surface_over_interior(render):
    """MaterialX's layer of a BSDF over a VDF is a surface over its interior (a glass over honey, Lama's dielectric):
    the interior is the material's volume in Cycles (it was added to the surface, where Cycles ignores it). A unit
    cube of a transmitting dielectric of IOR 1 (no refraction, no reflection) over an absorption of 1 lets e^-1 =
    0.368 of a white dome through (it was 1). OpenPBR's transmission depth is such an interior: a colour of 0.5 at a
    depth of 1 lets 0.5 through (its surface tint white; the colour as a tint at both faces gave about 0.25)."""
    def box(material: str) -> str:
        return (HEADER % 1) + f"""def Xform "world"
{{
    def Cube "box" (prepend apiSchemas = ["MaterialBindingAPI"])
    {{
        double size = 1
        rel material:binding = </world/mat>
    }}
    def Material "mat"
    {{
{material}
    }}
    def DomeLight "sky"
    {{
        float inputs:intensity = 1
    }}
    def Camera "cam"
    {{
        float focalLength = 50
        float horizontalAperture = 4
        float verticalAperture = 4
        float2 clippingRange = (0.1, 100)
        double3 xformOp:translate = (0, 0, 10)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }}
}}
"""

    layered = """        token outputs:mtlx:surface.connect = </world/mat/s.outputs:out>
        def Shader "glass"
        {
            uniform token info:id = "ND_dielectric_bsdf"
            float inputs:ior = 1
            float2 inputs:roughness = (0, 0)
            string inputs:scatter_mode = "T"
            token outputs:out
        }
        def Shader "honey"
        {
            uniform token info:id = "ND_absorption_vdf"
            float3 inputs:absorption = (1, 1, 1)
            token outputs:out
        }
        def Shader "l"
        {
            uniform token info:id = "ND_layer_vdf"
            token inputs:top.connect = </world/mat/glass.outputs:out>
            token inputs:base.connect = </world/mat/honey.outputs:out>
            token outputs:out
        }
        def Shader "s"
        {
            uniform token info:id = "ND_surface"
            token inputs:bsdf.connect = </world/mat/l.outputs:out>
            token outputs:out
        }"""
    openpbr = """        token outputs:mtlx:surface.connect = </world/mat/pbr.outputs:out>
        def Shader "pbr"
        {
            uniform token info:id = "ND_open_pbr_surface_surfaceshader"
            float inputs:base_weight = 0
            float inputs:specular_weight = 0
            float inputs:specular_ior = 1
            float inputs:transmission_weight = 1
            color3f inputs:transmission_color = (0.5, 0.5, 0.5)
            float inputs:transmission_depth = 1
            token outputs:out
        }"""
    value = middle(render("mtlx_interior", box(layered), samples=64))
    through = middle(render("mtlx_openpbr_depth", box(openpbr), samples=64))
    assert abs(value - 0.368) < 0.03, value
    assert abs(through - 0.5) < 0.03, through


def test_materialx_noise_is_materialx_noise(render):
    """MaterialX's noise nodes are MaterialX's own functions (our Cycles' mx_noise_texture, upstream's pull request
    #158054: ADR 0083), not Cycles' Noise, Voronoi and White Noise, which are other patterns: at fixed positions the
    values of MaterialX's own OSL (MaterialXGenOsl, rendered by Cycles' OSL)."""
    at = "vector3f inputs:position = (0.3, 0.7, 1.1)"
    cases = {
        "cell": (mtlx_node("n", "ND_cellnoise3d_float", "vector3f inputs:position = (0.5, 1.5, 2.5)"), 0.4342),
        "perlin": (mtlx_node("n", "ND_noise3d_float", f"{at}\n            float inputs:pivot = 0.5"), 0.3565),
        "fractal": (mtlx_node("n", "ND_fractal3d_float", at), -0.1018),
        "worley": (mtlx_node("n", "ND_worleynoise3d_float", at), 0.7385),
    }
    values = {}
    for name, (shaders, expected) in cases.items():
        pixels = render(f"mtlx_noise_{name}", plane(unlit(shaders, "/world/mat/n.outputs:out")))
        values[name] = (float(pixels[16:32, 16:32, 0].mean()), expected)
    wrong = {name: v for name, v in values.items() if abs(v[0] - v[1]) > 0.005}
    assert not wrong, f"(got, expected): {wrong}"


def test_materialx_anisotropy_follows_uv(render):
    """An anisotropic Standard Surface metal stretches its highlight along the UV map's tangent, as MaterialX (and
    Karma) do: swapping U and V turns the highlight, so a sun off to the side of the mirror direction lights the plane
    differently. Cycles' own default tangent is radial (the same for both UV maps)."""
    material = """        token outputs:mtlx:surface.connect = </world/mat/metal.outputs:out>
        def Shader "metal"
        {
            uniform token info:id = "ND_standard_surface_surfaceshader"
            float inputs:metalness = 1
            float inputs:base = 1
            color3f inputs:base_color = (1, 1, 1)
            float inputs:specular_roughness = 0.3
            float inputs:specular_anisotropy = 0.8
            token outputs:out
        }"""
    sun = ('    def DistantLight "sun"\n    {\n        float inputs:intensity = 20\n'
           '        float3 xformOp:rotateXYZ = (0, 12, 0)\n        uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]\n'
           '    }\n    def DomeLight "sky"')
    # The sun only: a uniform dome reflects the same whichever way the highlight stretches.
    stage = plane(material).replace('    def DomeLight "sky"', sun).replace(
        "float inputs:intensity = 1", "float inputs:intensity = 0")
    swapped = stage.replace("[(0,0),(1,0),(1,1),(0,1)]", "[(0,0),(0,1),(1,1),(1,0)]")
    along, across = middle(render("aniso_u", stage)), middle(render("aniso_v", swapped))
    assert max(along, across) > 1.5 * min(along, across), (along, across)


def test_osl_shading_system(render):
    """A stage's cycles:shading_system turns OSL on in cycles_usd_render (it made the scene before the delegate read
    the setting, so script nodes were dropped), and Cycles' own OSL nodes are found in this repository's install (an
    emission's node_emission.oso was not): a script node's 0.25 through an emission renders 0.25."""
    (render.folder / "quarter.osl").write_text("shader quarter(output color out = 0.25) { out = 0.25; }\n")
    material = """        token outputs:cycles:surface.connect = </world/mat/emission.outputs:emission>
        def Shader "script"
        {
            uniform token info:id = "cycles_script"
            asset inputs:filepath = @./quarter.osl@
            color3f outputs:out
        }
        def Shader "emission"
        {
            uniform token info:id = "cycles_emission"
            color3f inputs:color.connect = </world/mat/script.outputs:out>
            float inputs:strength = 1
            token outputs:emission
        }"""
    stage = plane(material).replace("    metersPerUnit = 1\n", '    metersPerUnit = 1\n    renderSettingsPrimPath = "/Render/settings"\n', 1)
    stage += """
def Scope "Render"
{
    def RenderSettings "settings"
    {
        rel camera = </world/cam>
        custom bool cycles:shading_system = 1
    }
}
"""
    if render.device != "CPU":
        return
    value = middle(render("osl_script", stage))
    assert abs(value - 0.25) < 0.01, value


def test_shader_registry(render):
    """Cycles' shader registry (sdrCycles, hydra/registry.h): its nodes in USD's shader registry as `cycles_<node>`,
    each input of the USD type USD Nodes and the delegate write (UsdShade's validation checks authored inputs against
    it: `bool`, `token` for menus and closures, `asset` for file names, no dots in names), with a label and the
    Houdini package's menu category. The category table (resources/sdr/categories.json) covers exactly Cycles'
    nodes: run houdini/src/sdr_categories.py again when they change."""
    import json

    result = subprocess.run([render.path, "--shaders"], capture_output=True, text=True, timeout=120, check=False)
    assert result.returncode == 0, result.stderr[-2000:]
    nodes = json.loads(result.stdout)
    assert len(nodes) > 90, len(nodes)
    principled = nodes["cycles_principled_bsdf"]
    assert principled["context"] == "surface" and principled["category"] == "Cycles/Shader", principled
    expected = {("cycles_principled_bsdf", "base_color"): "color3f", ("cycles_principled_bsdf", "distribution"): "token",
                ("cycles_image_texture", "filename"): "asset", ("cycles_image_texture", "tex_mapping_scale"): "vector3f",
                ("cycles_math", "use_clamp"): "bool", ("cycles_math", "value1"): "float",
                ("cycles_mix_closure", "closure1"): "token"}
    wrong = {key: nodes[key[0]]["inputs"].get(key[1]) for key, kind in expected.items()
             if nodes[key[0]]["inputs"].get(key[1]) != kind}
    assert not wrong, wrong
    assert nodes["cycles_principled_bsdf"]["outputs"] == {"BSDF": "token"}, nodes["cycles_principled_bsdf"]["outputs"]
    assert not [name for node in nodes.values() for name in node["inputs"] if "." in name]
    table = json.loads((REPO / "src" / "hydra" / "resources" / "sdr" / "categories.json").read_text())
    published = {name[len("cycles_"):] for name in nodes}
    tabled = {name for name in table if not name.startswith("convert_")}
    assert published == tabled, (sorted(published - tabled), sorted(tabled - published))


def test_light_and_shadow_links(render):
    """collection:lightLink lights only the left cube; collection:shadowLink leaves the right cube without shadow."""
    size = (192, 108)
    half = size[0] // 2
    everything = render("links_all", linked_cubes("", False), size).mean(axis=2)
    only_left = render("links_light", linked_cubes("light", False), size).mean(axis=2)
    assert everything[:, :half].mean() > 0.02 and everything[:, half:].mean() > 0.02, "both cubes lit"
    assert abs(only_left[:, :half].mean() / everything[:, :half].mean() - 1) < 0.15, "the left cube lit"
    assert only_left[:, half:].mean() < 0.1 * everything[:, half:].mean(), "the right cube dark"
    import numpy as np

    with_shadows = render("links_floor", linked_cubes("", True), size).mean(axis=2)
    without = render("links_shadow", linked_cubes("shadow", True), size).mean(axis=2)
    floor_right = np.zeros_like(with_shadows, dtype=bool)
    floor_right[int(size[1] * 0.5):int(size[1] * 0.62), int(size[0] * 0.76):int(size[0] * 0.95)] = True  # rows top down
    assert without[floor_right].mean() > with_shadows[floor_right].mean() * 1.3, "the right cube casts no shadow"


def test_implicit_cube_and_stage_units(render):
    """An implicit Cube renders like a mesh cube with flat faces, also in a centimetre stage; a stage without lights is
    black."""
    import numpy as np

    size = (160, 90)
    mesh = render("cube_mesh", lit_cube(1, False), size).mean(axis=2)
    lit = mesh > 0.05
    assert lit.sum() > 500, "the cube is in the picture and lit"
    for name, meters in (("cube_implicit", 1), ("cube_centimetres", 0.01)):
        pixels = render(name, lit_cube(meters, True), size).mean(axis=2)
        ratio = float(np.median(pixels[lit] / mesh[lit]))
        assert abs(ratio - 1) < 0.03, f"{name}: {ratio:.3f} of the mesh cube"
    dark = render("cube_dark", lit_cube(1, False, lit=False), size)
    assert dark.mean() < 0.01, "a stage without lights is black"


def test_catmull_rom_curve(render):
    """A non-periodic Catmull-Rom curve uses its end points as tangents: 4 points are one segment, x = -1 to 1, as
    Karma renders it."""
    import numpy as np

    size = (160, 90)
    pixels = render("curves", HEADER % 1 + CURVES, size).mean(axis=2)
    columns = np.where((pixels < 0.9).any(axis=0))[0]
    assert len(columns), "the curve renders"

    def column(x: float) -> float:  # 12 above, focal length 35, aperture 36, 160 pixels wide
        return 80 + x * 80 * 35 / (12 * 18)

    assert abs(columns.min() - column(-1)) <= 4 and abs(columns.max() - column(1)) <= 4, (columns.min(), columns.max())


def preview_shading_stage(mode: str, display_color: str = "", depth: bool = False,
                          color: str = "color3f cycles:integrator:preview_color = (0.2, 0.4, 0.6)") -> str:
    """The grey plane under the dome, seen straight down, with preview shading ``mode`` and ``color`` in its render
    settings (``depth``: and a depth RenderVar)."""
    stage = plane(PREVIEW % {"diffuse": "color3f inputs:diffuseColor = (0.5, 0.5, 0.5)", "color_space": ""})
    stage = stage.replace("    metersPerUnit = 1\n", '    metersPerUnit = 1\n    renderSettingsPrimPath = "/Render/settings"\n', 1)
    if display_color:
        stage = stage.replace("        rel material:binding = </world/mat>",
                              f"        color3f[] primvars:displayColor = [{display_color}]\n"
                              "        rel material:binding = </world/mat>", 1)
    products = "        rel products = </Render/product>\n" if depth else ""
    product = ("""    def RenderProduct "product"
    {
        rel orderedVars = </Render/product/depth>
        def RenderVar "depth"
        {
            uniform string sourceName = "depth"
        }
    }
""" if depth else "")
    return stage + f"""
def Scope "Render"
{{
    def RenderSettings "settings"
    {{
        rel camera = </world/cam>
        custom token cycles:integrator:preview_shading = "{mode}"
        custom {color}
{products}    }}
{product}}}
"""


def test_preview_shading(render):
    """Preview shading (ADR 0081 in USD Nodes): a camera ray's first hit is its colour under a headlight, whatever the
    material and the lights: the setting's colour, or the object's displayColor (0.8 grey without one). The plane
    faces the camera, so the headlight's |N . V| is about 1."""
    def colour(pixels):
        n = pixels.shape[0]
        return pixels[n // 3: 2 * n // 3, n // 3: 2 * n // 3].reshape(-1, 3).mean(axis=0)

    one = colour(render("preview_color", preview_shading_stage("color")))
    assert max(abs(a - b) for a, b in zip(one, (0.2, 0.4, 0.6))) < 0.02, one
    # As Blender's Hydra API passes a colour: a string (it has no vector values).
    text = colour(render("preview_color_string", preview_shading_stage(
        "color", color='string cycles:integrator:preview_color = "0.2 0.4 0.6"')))
    assert max(abs(a - b) for a, b in zip(text, (0.2, 0.4, 0.6))) < 0.02, text
    red = colour(render("preview_object", preview_shading_stage("object", "(1, 0, 0)")))
    assert abs(red[0] - 1.0) < 0.02 and red[1] < 0.01 and red[2] < 0.01, red
    grey = colour(render("preview_object_grey", preview_shading_stage("object")))
    assert max(abs(v - 0.8) for v in grey) < 0.02, grey
    normal = middle(render("preview_none", preview_shading_stage("none")))
    assert abs(normal - 0.5) < 0.03, normal  # the material under the dome, as test_dome_radiance
    # The data passes as in a normal render: viewports (Blender's Live) composite the image by its depth.
    shaded = middle(render("depth_none", preview_shading_stage("none", depth=True), channel="Depth.Z"))
    preview = middle(render("depth_preview", preview_shading_stage("color", depth=True), channel="Depth.Z"))
    assert shaded > 0.0 and abs(preview - shaded) < 1e-3 * shaded, (preview, shaded)
    # USD Nodes plan 37 › C8: the depth pass in metres, as Blender's Z (the app wrote stage units): the same numbers in
    # a centimetre stage are a hundredth of the distance.
    centimetres = preview_shading_stage("none", depth=True).replace("    metersPerUnit = 1\n",
                                                                    "    metersPerUnit = 0.01\n", 1)
    centi = middle(render("depth_centimetres", centimetres, channel="Depth.Z"))
    assert abs(centi - 0.01 * shaded) < 1e-3 * shaded, (centi, shaded)


def id_stage(aovs=()) -> str:
    """Three instances of a box in a row (a point instancer) and a small box above them on its own, seen from the
    front; the instances glow with their instanceId (white 0, 1, 2), the box is plain (a material: the
    default surface is cycles_usd_render's own). ``aovs``: RenderVars."""
    proto = (box("proto", 0, 0, 0, 1, 1, 1)
             .replace('def Mesh "proto"', 'def Mesh "proto" (prepend apiSchemas = ["MaterialBindingAPI"])')
             .replace('uniform token subdivisionScheme = "none"',
                      'uniform token subdivisionScheme = "none"\n        rel material:binding = </world/glow>'))
    single = (box("single", 0, 0, 2.5, 0.4, 0.4, 0.4)
              .replace('def Mesh "single"', 'def Mesh "single" (prepend apiSchemas = ["MaterialBindingAPI"])')
              .replace('uniform token subdivisionScheme = "none"',
                       'uniform token subdivisionScheme = "none"\n        rel material:binding = </world/plain>'))
    stage = HEADER % 1 + 'def Xform "world"\n{\n' + camera(35, (0, -12, 0), (0, 0, 0)) + f"""    def PointInstancer "row"
    {{
        point3f[] positions = [(-3, 0, 0), (0, 0, 0), (3, 0, 0)]
        int[] protoIndices = [0, 0, 0]
        rel prototypes = </world/row/protos/proto>
        def Scope "protos"
        {{
{proto}        }}
    }}
{single}    def Material "plain"
    {{
        token outputs:surface.connect = </world/plain/surface.outputs:surface>
        def Shader "surface"
        {{
            uniform token info:id = "UsdPreviewSurface"
            token outputs:surface
        }}
    }}
    def Material "glow"
    {{
        token outputs:surface.connect = </world/glow/surface.outputs:surface>
        def Shader "surface"
        {{
            uniform token info:id = "UsdPreviewSurface"
            color3f inputs:diffuseColor = (0, 0, 0)
            int inputs:useSpecularWorkflow = 1
            color3f inputs:specularColor = (0, 0, 0)
            color3f inputs:emissiveColor.connect = </world/glow/id.outputs:result>
            token outputs:surface
        }}
        def Shader "id"
        {{
            uniform token info:id = "UsdPrimvarReader_float3"
            token inputs:varname = "instanceId"
            float3 outputs:result
        }}
    }}
}}
"""
    if aovs:
        stage = stage.replace("    metersPerUnit = 1\n",
                              '    metersPerUnit = 1\n    renderSettingsPrimPath = "/Render/settings"\n', 1)
        targets = ", ".join(f"</Render/product/{a}>" for a in aovs)
        variables = "".join(f"""        def RenderVar "{a}"
        {{
            uniform token dataType = "int"
            uniform string sourceName = "{a}"
        }}
""" for a in aovs)
        stage += f"""
def Scope "Render"
{{
    def RenderSettings "settings"
    {{
        rel camera = </world/cam>
        rel products = </Render/product>
    }}
    def RenderProduct "product"
    {{
        rel orderedVars = [{targets}]
{variables}    }}
}}
"""
    return stage


def test_id_aovs(render):
    """Hydra's ID AOVs (picking): the instanceId is the instance's index in its instancer and -1 for a prim without
    instancer and the background; the primId one per prim, -1 for the background. Shaders write them only while a
    render pass binds them, and objects carry the IDs only when their shaders read them (USD Nodes plan 28 › C3); a
    shader reading the instanceId primvar gets it without the AOVs."""
    size = (96, 54)
    points = {"left": (27, 22), "middle": (27, 48), "right": (27, 73), "single": (7, 48), "background": (50, 5)}

    def ids(name, channel):
        pixels = render(name, id_stage(("primId", "instanceId")), size=size, samples=8, channel=channel)
        return {k: round(float(pixels[r, c])) for k, (r, c) in points.items()}

    instance = ids("ids_instance", "Instance ID.X")
    assert instance == {"left": 0, "middle": 1, "right": 2, "single": -1, "background": -1}, instance
    prim = ids("ids_prim", "Prim ID.X")
    assert prim["left"] == prim["middle"] == prim["right"] >= 0 and prim["single"] >= 0, prim
    assert prim["single"] != prim["left"] and prim["background"] == -1, prim
    # USD Nodes plan 37 › C3: geometry without a material (the default surface) has its ID too
    unbound = id_stage(("primId", "instanceId")).replace("rel material:binding = </world/plain>", "", 1)
    pixels = render("ids_unbound", unbound, size=size, samples=8, channel="Prim ID.X")
    assert round(float(pixels[points["single"]])) >= 0, float(pixels[points["single"]])

    glow = render("ids_shader", id_stage(), size=size, samples=8)
    values = [float(glow[r, c].mean()) for r, c in (points["left"], points["middle"], points["right"])]
    assert values[0] < 0.01 and abs(values[1] - 1) < 0.02 and abs(values[2] - 2) < 0.04, values


def test_primvars_named_as_passes_and_karma_ray_values(render):
    """USD Nodes plan 37 › C7: a RenderVar of sourceType primvar named as a pass (`normal`) is the primvar, not the
    pass; Karma's ray values (`ray:hitP`, `ray:hitN`) are the passes husk gives them, in cycles_usd_render too (they
    were dropped)."""
    stage = plane(PREVIEW % {"diffuse": "color3f inputs:diffuseColor = (0.5, 0.5, 0.5)", "color_space": ""})
    points = "point3f[] points = [(-500"
    assert points in stage
    stage = stage.replace(points, "color3f primvars:normal = (0.25, 0.5, 0.75)\n        " + points, 1)
    stage = stage.replace("    metersPerUnit = 1\n",
                          '    metersPerUnit = 1\n    renderSettingsPrimPath = "/Render/settings"\n', 1)
    variables = (("nrm", "normal", "primvar", "color3f"), ("P", "ray:hitP", "raw", "point3f"),
                 ("N", "ray:hitN", "raw", "normal3f"))
    stage += """
def Scope "Render"
{
    def RenderSettings "settings"
    {
        rel camera = </world/cam>
        rel products = </Render/product>
    }
    def RenderProduct "product"
    {
        rel orderedVars = [%s]
%s    }
}
""" % (", ".join(f"</Render/product/{name}>" for name, *_rest in variables), "".join(f'''        def RenderVar "{name}"
        {{
            uniform token dataType = "{data}"
            uniform string sourceName = "{source}"
            uniform token sourceType = "{kind}"
        }}
''' for name, source, kind, data in variables))
    primvar = [middle(render("pass_named_primvar", stage, channel=f"nrm.{c}")) for c in "RGB"]
    assert max(abs(a - b) for a, b in zip(primvar, (0.25, 0.5, 0.75))) < 0.01, primvar
    normal_z = middle(render("karma_hitN", stage, channel="Normal.Z"))
    assert abs(abs(normal_z) - 1) < 0.01, normal_z
    render("karma_hitP", stage, channel="Position.X")


def test_render_vars_of_one_name(render):
    """USD Nodes plan 37 › C9: two shader AOVs of one source get channels of their own (they had one name); two
    RenderVars of one prim name in different scopes that render different things are an error, not the first one's
    pixels twice."""
    def stage(first: str, second: str, sources: tuple[str, str]) -> str:
        base = id_stage().replace("    metersPerUnit = 1\n",
                                  '    metersPerUnit = 1\n    renderSettingsPrimPath = "/Render/settings"\n', 1)
        variables = "".join(f'''    def Scope "{scope}"
    {{
        def RenderVar "{name}"
        {{
            uniform token dataType = "color3f"
            uniform string sourceName = "{source}"
            uniform token sourceType = "raw"
        }}
    }}
''' for scope, name, source in (("a", first, sources[0]), ("b", second, sources[1])))
        return base + f'''
def Scope "Render"
{{
    def RenderSettings "settings"
    {{
        rel camera = </world/cam>
        rel products = </Render/product>
    }}
    def RenderProduct "product"
    {{
        rel orderedVars = [</Render/a/{first}>, </Render/b/{second}>]
    }}
{variables}}}
'''

    render("vars_one_source", stage("first", "second", ("mask", "mask")), size=(32, 32), samples=1,
           channel="second.R")
    usd = render.folder / "vars_one_name.usda"
    usd.write_text(stage("glow", "glow", ("mask", "matte")))
    result = subprocess.run([render.path, str(usd), str(render.folder / "vars_one_name.####.exr"), "--frames", "1",
                             "--resolution", "32x32", "--samples", "1", "--camera", "/world/cam", "--device",
                             render.device], capture_output=True, text=True, timeout=300, check=False)
    assert result.returncode == 2 and "two RenderVars named glow" in result.stdout, \
        (result.returncode, result.stdout[-800:])


def nested_forest(arrays: bool, motion: bool, tint: bool = True, deform: bool = False, vector: bool = False,
                  sss: bool = False, emit: bool = False) -> str:
    """Two trees of a nested point instancer seen from above, the second turned and scaled, each a trunk and an
    instancer of three leaves under a sun: per-tree displayColor on the forest (the trunks' default surface), a per-leaf
    "tint" on the leaves (their diffuse colour; ``tint`` false: a constant green; not emission, which a mesh light's
    sampling would expand). ``arrays``: cycles:instance_arrays; ``motion``: both
    levels move over the shutter; ``deform``: the leaf's points move (it flutters); ``vector``: a motion pass
    (Blender's "vector"), without motion blur; ``sss``: the leaves are small boxes of a subsurface Principled BSDF
    whose normal is a Bevel node's (Cycles nodes: local rays on each placement); ``emit``: the leaves glow (mesh
    lights, an emitter per placement)."""
    def positions(still, moved):
        return (f"point3f[] positions.timeSamples = {{ 1: {still}, 2: {moved} }}" if motion
                else f"point3f[] positions = {still}")
    tile = """int[] faceVertexCounts = [4]
                        int[] faceVertexIndices = [0, 1, 2, 3]
                        point3f[] points = [(-{s}, -{s}, 0), ({s}, -{s}, 0), ({s}, {s}, 0), (-{s}, {s}, 0)]"""
    flutter = """int[] faceVertexCounts = [4]
                        int[] faceVertexIndices = [0, 1, 2, 3]
                        point3f[] points.timeSamples = {
                            1: [(-0.6, -0.6, 0), (0.6, -0.6, 0), (0.6, 0.6, 0), (-0.6, 0.6, 0)],
                            2: [(-0.6, -0.6, 0), (0.6, -0.6, 0), (0.9, 0.9, 0.3), (-0.3, 0.9, 0.3)]
                        }"""
    cube = "\n".join(line.strip() for line in box("leaf", 0, 0, 0, 0.6, 0.6, 0.3).splitlines()[2:-1])
    stage = HEADER % 1
    stage = stage.replace("    metersPerUnit = 1\n", '    metersPerUnit = 1\n    renderSettingsPrimPath = "/Render/settings"\n'
                          "    timeCodesPerSecond = 24\n    startTimeCode = 1\n    endTimeCode = 2\n", 1)
    return stage + f"""def Xform "world"
{{
    def PointInstancer "forest"
    {{
        rel prototypes = [</world/forest/protos/tree>]
        int[] protoIndices = [0, 0]
        {positions("[(-3, 0, 0), (3, 0, 0)]", "[(-2, 0.5, 0), (4, 0.5, 0)]")}
        quath[] orientations = [(1, 0, 0, 0), (0.7071068, 0, 0, 0.7071068)]
        float3[] scales = [(1, 1, 1), (1.3, 1.3, 1.3)]
        color3f[] primvars:displayColor = [(1, 0.2, 0.1), (0.1, 0.3, 1)] (interpolation = "vertex")
        def Scope "protos"
        {{
            def Xform "tree"
            {{
                def Mesh "trunk"
                {{
                        {tile.format(s=0.4)}
                }}
                def PointInstancer "leaves"
                {{
                    rel prototypes = [</world/forest/protos/tree/leaves/protos/leaf>]
                    int[] protoIndices = [0, 0, 0]
                    {positions("[(-1.2, 1.8, 0), (1.2, 1.8, 0), (0, -1.8, 0)]",
                               "[(-1.2, 2.3, 0), (1.2, 2.3, 0), (0, -1.3, 0)]")}
                    color3f[] primvars:tint = [(1, 0, 0), (0, 1, 0), (0, 0, 1)] (interpolation = "vertex")
                    def Scope "protos"
                    {{
                        def Mesh "leaf" (prepend apiSchemas = ["MaterialBindingAPI"])
                        {{
                        {cube if sss else (flutter if deform else tile.format(s=0.6))}
                        rel material:binding = </world/{"skin" if sss else "glow"}>
                        }}
                    }}
                }}
            }}
        }}
    }}
    def Material "skin"
    {{
        token outputs:cycles:surface.connect = </world/skin/bsdf.outputs:BSDF>
        def Shader "bsdf"
        {{
            uniform token info:id = "cycles_principled_bsdf"
            color3f inputs:base_color = (0.8, 0.4, 0.2)
            float inputs:subsurface_weight = 1
            float inputs:subsurface_scale = 0.5
            normal3f inputs:normal.connect = </world/skin/bevel.outputs:normal>
            token outputs:BSDF
        }}
        def Shader "bevel"
        {{
            uniform token info:id = "cycles_bevel"
            float inputs:radius = 0.15
            int inputs:samples = 4
            normal3f outputs:normal
        }}
    }}
    def Material "glow"
    {{
        token outputs:surface.connect = </world/glow/surface.outputs:surface>
        def Shader "surface"
        {{
            uniform token info:id = "UsdPreviewSurface"
            {"color3f inputs:diffuseColor.connect = </world/glow/tint.outputs:result>" if tint
             else "color3f inputs:diffuseColor = (0.1, 0.9, 0.2)"}
            {"color3f inputs:emissiveColor = (0.5, 2, 0.5)" if emit else ""}
            token outputs:surface
        }}
        def Shader "tint"
        {{
            uniform token info:id = "UsdPrimvarReader_float3"
            token inputs:varname = "tint"
            float3 outputs:result
        }}
    }}
    def DistantLight "sun"
    {{
        float inputs:intensity = 3
        bool inputs:normalize = 1
    }}
    def Camera "cam"
    {{
        float focalLength = 35
        float horizontalAperture = 36
        float verticalAperture = 36
        double shutter:open = 0
        double shutter:close = {1 if motion and not vector else 0}
        double3 xformOp:translate = (0, 0, 14)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }}
}}

def Scope "Render"
{{
    def RenderSettings "settings"
    {{
        rel camera = </world/cam>
        custom bool cycles:instance_arrays = {1 if arrays else 0}
{"        rel products = </Render/product>" if vector else ""}
    }}
{'''    def RenderProduct "product"
    {
        rel orderedVars = [</Render/product/color>, </Render/product/vector>]
        def RenderVar "color"
        {
            uniform string sourceName = "color"
        }
        def RenderVar "vector"
        {
            uniform string sourceName = "vector"
        }
    }''' if vector else ""}
}}
"""


def test_instance_arrays(render):
    """Instance arrays (USD Nodes ADR 0082: instanced prims placed by Cycles) render nested instancing as the
    per-instance objects do: transforms through both levels, the inner and outer primvars, motion of both levels. On
    the CPU (Embree, E2) and CUDA (Cycles' own BVH, E3), chains without what the first version flattens are nested
    (one object, the kernel places it, its colour, random number, primvars and motion per placement); the others are
    expanded into objects (E1). Transforms are composed in floats instead of doubles, so a few edge pixels may differ a little."""
    cases = [("still", False, True, False), ("motion", True, True, False), ("plain", False, False, False),
             ("deform", True, True, True), ("vector", True, True, False), ("sss", False, False, False),
             ("emit", False, False, False)]
    for name, motion, tint, deform in cases:
        vector, sss, emit = name == "vector", name == "sss", name == "emit"
        channel = "Vector.Z" if vector else ""  # the movement to the next frame (the first frame has no previous)
        on = render(f"arrays_{name}", nested_forest(True, motion, tint, deform, vector, sss, emit), size=(96, 96),
                    samples=16, channel=channel)
        placed = render.output
        off = render(f"objects_{name}", nested_forest(False, motion, tint, deform, vector, sss, emit),
                     size=(96, 96), samples=16, channel=channel)
        if vector:
            on = on[..., None]
            off = off[..., None]
        assert "CYCLES_USD_RENDER_INSTANCES" not in render.output, name
        # 2 trunks and 6 leaves, nested: the leaves' per-leaf tint a per-placement attribute, both levels' motion
        # interpolated at the ray's time, the fluttering leaf's motion its geometry's.
        expected = "placed 2 nested 2 (8 instances)"
        assert f"CYCLES_USD_RENDER_INSTANCES {expected}" in placed, (name, placed[-500:])
        difference = abs(on - off).max(axis=2)
        if name == "vector":
            # the motion pass: each pixel's movement to the previous and next frame, as the expanded objects' (pixels)
            assert abs(on).max() > 1.0, (name, abs(on).max())
            assert abs(on - off).mean() < 1e-3 and (difference > 0.05).mean() < 0.005, \
                (name, abs(on - off).mean(), (difference > 0.05).mean())
            continue
        # the leaves' red, green and blue tints, the trunks' colours under the sun, a black background
        assert (not tint or min(on[..., c].max() for c in range(3)) > 0.5) and 0.005 < on.mean() < 0.5, (name, on.mean())
        if sss or emit:  # random walks, bevel samples, mesh lights: noise of 16 samples, the same on average
            assert abs(on.mean() - off.mean()) < 0.02 * off.mean() and difference.mean() < 0.02, \
                (name, on.mean(), off.mean(), difference.mean())
            continue
        assert difference.mean() < 1e-3 and (difference > 0.02).mean() < 0.005, \
            (name, difference.mean(), (difference > 0.02).mean())


def test_instance_arrays_turning_fast(render):
    """Plan 37 › D7 (USD Nodes), a guard: the trees turn 170° over the shutter, their leaves far out. The kernel
    interpolates a nested element's rotation between its keys (a slerp: an even turn) while the placements' bounds
    are the boxes at the keys, which the sweep leaves — the review expected the leaves clipped there on CUDA. They are
    not (2026-12-10: complete arcs on CUDA and the CPU). The reference is the same turn in 35 keys (every 5°) — the
    expanded objects are no reference: they interpolate the composed transform, another path for so large a turn."""
    import math

    def turn(degrees: float, base: float) -> str:
        half = math.radians(degrees + base) / 2
        return f"({math.cos(half):.7f}, 0, 0, {math.sin(half):.7f})"

    def orientations(keys: int) -> str:
        samples = ", ".join(f"{1 + i / (keys - 1):.6f}: [{turn(170 * i / (keys - 1), 0)}, {turn(170 * i / (keys - 1), 90)}]"
                            for i in range(keys))
        return "quath[] orientations.timeSamples = { " + samples + " }"

    still = "quath[] orientations = [(1, 0, 0, 0), (0.7071068, 0, 0, 0.7071068)]"
    leaves = ("point3f[] positions.timeSamples = { 1: [(-1.2, 1.8, 0), (1.2, 1.8, 0), (0, -1.8, 0)], "
              "2: [(-1.2, 2.3, 0), (1.2, 2.3, 0), (0, -1.3, 0)] }")
    base = nested_forest(True, True, True, False, False, False, False)
    assert still in base and leaves in base
    # the leaves far out along x: a tree's box at either key is thin, the turn sweeps them 4 units off it
    base = base.replace(leaves, "point3f[] positions = [(2.5, 0, 0), (3.5, 0, 0), (4.5, 0, 0)]", 1)
    two = render("turning_2_keys", base.replace(still, orientations(2), 1), size=(96, 96), samples=64)
    dense = render("turning_35_keys", base.replace(still, orientations(35), 1), size=(96, 96), samples=64)
    assert 0.005 < dense.mean() < 0.5, dense.mean()
    difference = abs(two - dense).max(axis=2)
    assert abs(two.mean() - dense.mean()) < 0.03 * dense.mean() and (difference > 0.1).mean() < 0.01, \
        (two.mean(), dense.mean(), (difference > 0.1).mean())



def bushy_forest(arrays: bool, motion: bool = False, tint: bool = True, deform: bool = False, vector: bool = False,
                 sss: bool = False, emit: bool = False, own="", hidden="") -> str:
    """``nested_forest`` with assets instead of single meshes: each trunk has a branch, a knot (a sphere) and twigs
    (curves), each leaf a vein and seeds (points), all with transforms of their own. The branch and the vein come before the
    mesh the forest had, so the first of an asset is not it. ``motion``: the branch and the vein turn over the shutter
    besides the levels; ``own``: the branch's transform over the frames instead; ``hidden``: lines for the branch and the
    vein (what the first of an asset may be)."""
    turn = "xformOp:rotateZ.timeSamples = {{ 1: {a}, 2: {b} }}" if motion else "xformOp:rotateZ = {a}"

    def part(name, sizes, translate, a, b, material="", lines=""):
        order = '["xformOp:translate", "xformOp:rotateZ", "xformOp:scale"]'
        head, body = box(name, 0, 0, 0, *sizes).split("    {\n", 1)
        api = ' (prepend apiSchemas = ["MaterialBindingAPI"])\n' if material else "\n"
        return (head.rstrip("\n") + api + "    {\n" + f"""        double3 xformOp:translate = {translate}
        float {turn.format(a=a, b=b)}
        float3 xformOp:scale = (1, 1.2, 0.8)
        uniform token[] xformOpOrder = {order}
{lines}{f"        rel material:binding = </world/{material}>" if material else ""}
""" + body)

    branch = part("branch", (0.7, 0.12, 0.1), "(0.5, 0.2, 0.3)", 35, 65, "", hidden)
    if own:
        still = "        double3 xformOp:translate = (0.5, 0.2, 0.3)\n"
        assert still in branch
        branch = branch.replace(still, "        double3 " + own + "\n", 1)
    vein = part("vein", (0.75, 0.06, 0.05), "(0, 0, 0.35)", 40, 10, "glow", hidden)
    wood = branch + """    def Sphere "knot"
    {
        double radius = 0.3
        double3 xformOp:translate = (-0.4, -0.5, 0.2)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
    def BasisCurves "twigs"
    {
        uniform token type = "linear"
        int[] curveVertexCounts = [3, 3]
        point3f[] points = [(-0.4, 0, 0.1), (-0.9, 0.3, 0.2), (-1.1, 0.8, 0.2), (0.4, -0.3, 0.1), (0.8, -0.6, 0.2), (1.2, -0.6, 0.2)]
        float[] widths = [0.12] (interpolation = "constant")
        double3 xformOp:translate = (0, 0.1, 0)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
"""
    seeds = """    def Points "seeds" (prepend apiSchemas = ["MaterialBindingAPI"])
    {
        point3f[] points = [(-0.4, -0.4, 0), (0.4, -0.4, 0), (0.4, 0.4, 0)]
        float[] widths = [0.25] (interpolation = "constant")
        double3 xformOp:translate = (0, 0, 0.4)
        uniform token[] xformOpOrder = ["xformOp:translate"]
        rel material:binding = </world/glow>
    }
"""
    stage = nested_forest(arrays, motion, tint, deform, vector, sss, emit)
    trunk, leaf = '                def Mesh "trunk"\n', '                        def Mesh "leaf" (prepend'
    end = f'rel material:binding = </world/{"skin" if sss else "glow"}>\n                        }}\n'
    assert stage.count(trunk) == stage.count(leaf) == stage.count(end) == 1
    stage = stage.replace(trunk, wood + trunk, 1).replace(end, end + "}\n", 1)
    return stage.replace(leaf, 'def Xform "leaf"\n{\n' + vein + seeds + '                        def Mesh "blade" (prepend', 1)


def test_motion_vectors_of_moving_parts(render):
    """The vector pass of nested instances has what the prototype itself moves inside its placement (the branch and the
    vein turn), not only the levels: without motion blur the object's own motion is the motion pass's, which nested
    placements did not read. Still and deforming leaves, as the per-instance objects."""
    for name, options in (("turning", {}), ("deforming", {"deform": True})):
        on, off = (render(f"part_vectors_{name}_{arrays}", bushy_forest(arrays, motion=True, vector=True, **options),
                          size=(96, 96), samples=16, channel="Vector.Z") for arrays in (True, False))
        difference = abs(on - off)
        assert abs(on).max() > 1.0 and difference.mean() < 2e-3 and (difference > 0.05).mean() < 0.01, \
            (name, abs(on).max(), difference.mean(), (difference > 0.05).mean())


def test_assets_of_many_meshes(render):
    """The meshes of an asset stand at the same placements: they share one acceleration structure, the asset's objects inside
    its levels (InstanceAsset; one each made a ray enter as many as the asset has meshes, Moana's plants thousands).
    The same image as the per-instance objects: each object's own transform (moving too), curves and points, colours by
    placement, local queries, mesh lights, a first object the camera does not see."""
    for name, options in (("still", {}), ("motion", {"motion": True}), ("deform", {"motion": True, "deform": True}),
                          ("sss", {"tint": False, "sss": True}), ("emit", {"tint": False, "emit": True}),
                          ("unseen", {"hidden": "        bool primvars:cycles:object:visible_camera = 0\n"})):
        noisy = name in ("sss", "emit")
        samples = 64 if noisy or "motion" in options else 16
        on = render(f"assets_{name}", bushy_forest(True, **options), size=(96, 96), samples=samples)
        # trees: trunk, branch, knot, twigs; leaves: blade, vein, seeds
        assert "INSTANCES placed 7 nested 7 (26 instances) in 2 structures" in render.output, (name, render.output[-500:])
        off = render(f"assets_{name}_objects", bushy_forest(False, **options), size=(96, 96), samples=samples)
        difference = abs(on - off).max(axis=2)
        if noisy:
            assert abs(on.mean() - off.mean()) < 0.02 * off.mean() and difference.mean() < 0.02, \
                (name, on.mean(), off.mean(), difference.mean())
        else:
            assert 0.005 < on.mean() < 0.5 and difference.mean() < 2e-3 and (difference > 0.02).mean() < 0.01, \
                (name, on.mean(), difference.mean(), (difference > 0.02).mean())


def test_assets_between_frames(render):
    """What is kept of an asset between updates is what a first render makes: frame 2 after frame 1 in one session is frame
    2 alone, when one of its meshes moves inside it, and when its first one goes (another stands for it)."""
    for name, options in (("part", {"own": "xformOp:translate.timeSamples = { 1: (0.5, 0.2, 0.3), 2: (-0.6, 0.9, 0.5) }"}),
                          ("gone", {"hidden": '        token visibility.timeSamples = { 1: "inherited", 2: "invisible" }\n'})):
        stage = bushy_forest(True, **options)
        both = render(f"assets_{name}_both", stage, size=(96, 96), samples=16, frames="1-2")
        alone = render(f"assets_{name}_alone", stage, size=(96, 96), samples=16, frames="2")
        first = render(f"assets_{name}_first", stage, size=(96, 96), samples=16)
        difference = abs(both - alone).max(axis=2)
        assert difference.mean() < 1e-3 and (difference > 0.02).mean() < 0.005, \
            (name, difference.mean(), (difference > 0.02).mean())
        assert abs(both - first).mean() > 1e-3, (name, "nothing changed", abs(both - first).mean())


SHADER_AOVS = (("beauty", "color4f", "color", "raw"), ("mask_rgb", "color3f", "mask", "raw"),
               ("matte", "float", "matte", "raw"), ("tint", "color3f", "tint", "primvar"),
               ("wear", "float", "wear", "primvar"), ("diffuse_light", "color3f", "C<RD>L", "lpe"),
               ("unsupported", "color3f", "C<RD><RD>L", "lpe"))
"""(RenderVar, dataType, sourceName, sourceType) of ``test_shader_aovs``."""


def test_shader_aovs(render):
    """What materials and geometry give besides Cycles' passes, in the file: AOV Output nodes (a colour, a value, chained
    in one material), primvars, and the standard light path expressions as the pass that holds the same light. An
    expression Cycles has no pass for is told and leaves the others alone."""
    variables = "".join(f'''    def RenderVar "{name}"
    {{
        uniform token dataType = "{data}"
        uniform string sourceName = "{source}"
        uniform token sourceType = "{kind}"
    }}
''' for name, data, source, kind in SHADER_AOVS)
    targets = ", ".join(f"</Render/{name}>" for name, *_rest in SHADER_AOVS)
    stage = (HEADER % 1).replace("    metersPerUnit = 1\n",
                                 '    metersPerUnit = 1\n    renderSettingsPrimPath = "/Render/settings"\n', 1)
    stage += f'''def Xform "world"
{{
    def Mesh "plane" (prepend apiSchemas = ["MaterialBindingAPI"])
    {{
        point3f[] points = [(-5,-5,0),(5,-5,0),(5,5,0),(-5,5,0)]
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0,1,2,3]
        color3f[] primvars:tint = [(0.2, 0.4, 0.6)] (interpolation = "constant")
        float[] primvars:wear = [0.7] (interpolation = "constant")
        rel material:binding = </world/mat>
    }}
    def Material "mat"
    {{
        token outputs:cycles:surface.connect = </world/mat/matte.outputs:out>
        def Shader "bsdf"
        {{
            uniform token info:id = "cycles_diffuse_bsdf"
            color3f inputs:color = (0.5, 0.5, 0.5)
            token outputs:BSDF
        }}
        def Shader "mask"
        {{
            uniform token info:id = "cycles_aov_output"
            string inputs:name = "mask"
            color3f inputs:color = (1, 0.25, 0)
            token inputs:shader.connect = </world/mat/bsdf.outputs:BSDF>
            token outputs:out
        }}
        def Shader "matte"
        {{
            uniform token info:id = "cycles_aov_output"
            string inputs:name = "matte"
            float inputs:value = 0.3
            token inputs:shader.connect = </world/mat/mask.outputs:out>
            token outputs:out
        }}
    }}
    def DomeLight "sky"
    {{
        float inputs:intensity = 1
    }}
    def Camera "cam"
    {{
        float focalLength = 50
        float horizontalAperture = 36
        float verticalAperture = 36
        float2 clippingRange = (0.1, 100)
        double3 xformOp:translate = (0, 0, 8)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }}
}}
def Scope "Render"
{{
{variables}    def RenderProduct "product"
    {{
        token productName = "shader_aovs_product.exr"
        rel orderedVars = [{targets}]
    }}
    def RenderSettings "settings"
    {{
        rel camera = </world/cam>
        rel products = </Render/product>
    }}
}}
'''
    values = {}
    for channel in ("mask.R", "mask.G", "matte.X", "tint.R", "tint.B", "wear.X", "diffuse_light.R"):
        values[channel] = middle(render("shader_aovs", stage, samples=16, channel=channel))
        assert "no Cycles pass for AOV 'C<RD><RD>L'" in render.output, render.output[-500:]
    expected = {"mask.R": 1.0, "mask.G": 0.25, "matte.X": 0.3, "tint.R": 0.2, "tint.B": 0.6, "wear.X": 0.7,
                "diffuse_light.R": 0.5}  # a 0.5 albedo under a white dome: direct light, albedo included
    wrong = {channel: values[channel] for channel, value in expected.items() if abs(values[channel] - value) > 0.02}
    assert not wrong, wrong


def test_instance_arrays_between_frames(render):
    """What the devices keep of instance arrays between updates (acceleration structures per level, the kernel's tables,
    bounds) is what a first render makes: frame 2 after frame 1 in one session is frame 2 alone — something moving beside
    a still forest (all of it kept), and the forest's own levels moving."""
    mover = """    def Cube "mover"
    {
        double size = 1
        double3 xformOp:translate.timeSamples = { 1: (0, 0, 1), 2: (1.5, -1, 1) }
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
"""
    sun = '    def DistantLight "sun"'
    for name, motion in (("still", False), ("moving", True)):
        stage = nested_forest(True, motion, True, False, False, False, False).replace(sun, mover + sun, 1)
        both = render(f"frames_{name}_both", stage, size=(96, 96), samples=16, frames="1-2")
        alone = render(f"frames_{name}_alone", stage, size=(96, 96), samples=16, frames="2")
        first = render(f"frames_{name}_first", stage, size=(96, 96), samples=16)
        difference = abs(both - alone).max(axis=2)
        assert difference.mean() < 1e-3 and (difference > 0.02).mean() < 0.005,             (name, difference.mean(), (difference > 0.02).mean())
        assert abs(both - first).mean() > 5e-3, (name, "nothing moved")


def test_a_deforming_prototype_under_still_instancers_between_frames(render):
    """USD Nodes plan 37 › D2: OptiX keeps a nested level whose array did not change, keyed by its child's handle,
    which a refit of the prototype's BVH keeps: the fluttering leaf of frame 2 was traced inside frame 1's bounds
    (clipped). Frame 2 after frame 1 is frame 2 alone."""
    stage = nested_forest(True, False, True, True, False, False, False)
    both = render("flutter_still_both", stage, size=(96, 96), samples=16, frames="1-2")
    alone = render("flutter_still_alone", stage, size=(96, 96), samples=16, frames="2")
    first = render("flutter_still_first", stage, size=(96, 96), samples=16)
    difference = abs(both - alone).max(axis=2)
    assert abs(both - first).mean() > 1e-3, "the leaves deform"
    assert difference.mean() < 1e-3 and (difference > 0.02).mean() < 0.005, \
        (difference.mean(), (difference > 0.02).mean())


def deforming_quad(samples: str, blur: bool) -> str:
    """A ground and a quad whose points have the time samples ``samples`` ("time: points, …") under a sun, seen from
    above; ``blur``: a shutter of half a frame around each frame, the quad's motion steps from its time samples
    inside it (Karma's samplesfromstage: 2 + the samples strictly inside the shutter)."""
    return HEADER % 1 + f"""def Xform "world"
{{
{box("ground", 0, 0, -1, 6, 6, 0.1)}    def Mesh "flutter"
    {{
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points.timeSamples = {{ {samples} }}
        uniform token subdivisionScheme = "none"
        int primvars:karma:object:samplesfromstage = {1 if blur else 0}
    }}
    def DistantLight "sun"
    {{
        float inputs:intensity = 3
        bool inputs:normalize = 1
    }}
    def Camera "cam"
    {{
        float focalLength = 35
        float horizontalAperture = 36
        float verticalAperture = 36
        double shutter:open = {-0.25 if blur else 0}
        double shutter:close = {0.25 if blur else 0}
        double3 xformOp:translate = (0, 0, 14)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }}
}}
"""


def test_a_deforming_mesh_refits_its_bvh_between_frames(render):
    """A viewport's BVH (--bvh dynamic): a mesh whose points move is refitted, not built again — every write of the
    positions tagged all of its sockets as modified, which the delegate took for new motion steps. Built again when
    its motion steps do change (a refit keeps the old time steps: Embree read freed buffers). Without motion blur,
    with it and the same steps, with it and other steps (3 → 5): frame 2 after frame 1 in one session is frame 2
    alone, and the log says which it was."""
    flat = "[(-3, -2, 0), (2, -2, 0), (2, 2, 0), (-3, 2, 0)]"
    bent = "[(-3, -2, 0), (2, -2, 0), (3, 3, 2), (-2, 3, 2)]"
    half = "[(-3, -2, 0), (2, -2, 0), (2.5, 2.5, 1), (-2.5, 2.5, 1)]"
    cases = (("still_shutter", deforming_quad(f"0: {flat}, 1: {flat}, 2: {bent}, 3: {bent}", False), "Refitting"),
             ("same_steps", deforming_quad(f"0: {flat}, 1: {flat}, 2: {bent}, 3: {bent}", True), "Refitting"),
             ("other_steps", deforming_quad(f"0: {flat}, 0.9: {flat}, 1: {flat}, 1.1: {half}, 2: {bent}, 3: {bent}",
                                            True), "Building"))
    dynamic = ("--bvh", "dynamic")
    logged = os.environ.get("CYCLES_USD_RENDER_LOG")
    os.environ["CYCLES_USD_RENDER_LOG"] = "debug"
    try:
        for name, stage, expected in cases:
            both = render(f"deform_{name}_both", stage, size=(96, 96), samples=16, frames="1-2", extra=dynamic)
            log = [line for line in (render.output + render.errors).splitlines() if "BVH of /world/flutter" in line]
            alone = render(f"deform_{name}_alone", stage, size=(96, 96), samples=16, frames="2", extra=dynamic)
            first = render(f"deform_{name}_first", stage, size=(96, 96), samples=16, extra=dynamic)
            difference = abs(both - alone).max(axis=2)
            assert difference.mean() < 1e-3 and (difference > 0.02).mean() < 0.005, \
                (name, difference.mean(), (difference > 0.02).mean())
            assert abs(both - first).mean() > 1e-3, (name, "nothing moved")
            assert len(log) >= 2 and f"{expected} BVH of" in log[-1], (name, log[-3:])
    finally:
        if logged is None:
            os.environ.pop("CYCLES_USD_RENDER_LOG", None)
        else:
            os.environ["CYCLES_USD_RENDER_LOG"] = logged


def test_instance_arrays_of_curves(render):
    """USD Nodes plan 37 › D5: the kernel's features came from the scene's objects before the instance arrays placed
    any: a point instancer of curves alone rendered without curves where the features pick the kernels (OptiX).
    Nested and expanded render alike, curves seen (the sky's white behind dark curves)."""
    def stage(arrays: bool) -> str:
        return (HEADER % 1).replace("    metersPerUnit = 1\n", '    metersPerUnit = 1\n    renderSettingsPrimPath = '
                                    '"/Render/settings"\n', 1) + f'''def Xform "world"
{{
    def DomeLight "sky"
    {{
    }}
    def Camera "cam"
    {{
        float focalLength = 35
        float horizontalAperture = 36
        float verticalAperture = 36
        double3 xformOp:translate = (0, 0, 12)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }}
    def PointInstancer "scatter"
    {{
        rel prototypes = </world/scatter/protos/strand>
        int[] protoIndices = [0, 0, 0]
        point3f[] positions = [(0, -2, 0), (0, 0, 0), (0, 2, 0)]
        def Scope "protos"
        {{
            def BasisCurves "strand"
            {{
                uniform token type = "linear"
                int[] curveVertexCounts = [2]
                point3f[] points = [(-3, 0, 0), (3, 0, 0)]
                float[] widths = [0.4] (interpolation = "constant")
                color3f[] primvars:displayColor = [(0, 0, 0)]
            }}
        }}
    }}
}}
def Scope "Render"
{{
    def RenderSettings "settings"
    {{
        rel camera = </world/cam>
        custom bool cycles:instance_arrays = {1 if arrays else 0}
    }}
}}
'''
    on = render("curve_arrays", stage(True), size=(64, 64), samples=4)
    off = render("curve_objects", stage(False), size=(64, 64), samples=4)
    assert off.mean() < 0.95 * float(off.max()), ("the curves are in the picture", off.mean())
    assert abs(on.mean() - off.mean()) < 0.02 * off.mean(), (on.mean(), off.mean())


def test_instance_arrays_with_shadow_linking(render):
    """A light with a shadow link puts every object of the stage in a shadow set, which kept every chain from nesting
    (ALab: 0 of 3368, Moana as objects). Nested now, and lit as the expanded objects are, over a ground that shows the
    shadows of a lamp: the link leaves out a far cube only (the usual kind: everything else casts), the forest (the
    lamp shines through it), or everything but the forest; both levels moving; subsurface and glowing leaves. The
    path goes through Cycles' shadow-linking kernels, which keep the hit's placement (USD Nodes plan 37 › D1)."""
    links = {"far": (1, "excludes", "/world/far"), "forest_out": (1, "excludes", "/world/forest"),
             "forest_only": (0, "includes", "/world/forest")}

    def linked(arrays, link, motion=False, sss=False, emit=False):
        root, kind, target = links[link]
        lamp = f'''    def SphereLight "lamp" (
        prepend apiSchemas = ["CollectionAPI:shadowLink"]
    )
    {{
        float inputs:intensity = 300
        float inputs:radius = 0.3
        double3 xformOp:translate = (0, -2, 6)
        uniform token[] xformOpOrder = ["xformOp:translate"]
        uniform bool collection:shadowLink:includeRoot = {root}
        rel collection:shadowLink:{kind} = <{target}>
    }}
''' + box("far", 60, 60, 60, 1, 1, 1) + box("ground", 0, 0, -2, 8, 8, 0.1)
        sun = '    def DistantLight "sun"'
        stage = nested_forest(arrays, motion, False, False, False, sss, emit).replace(sun, lamp + sun, 1)
        return stage.replace("float inputs:intensity = 3\n", "float inputs:intensity = 0.3\n", 1)

    images = {}
    for name, link, options in (("far", "far", {}), ("forest_out", "forest_out", {}), ("forest_only", "forest_only", {}),
                                ("motion", "far", {"motion": True}), ("sss", "far", {"sss": True}),
                                ("emit", "far", {"emit": True})):
        samples = 64 if name in ("sss", "emit") else 16  # random walks and mesh lights: noise
        on = render(f"shadow_link_arrays_{name}", linked(True, link, **options), size=(96, 96), samples=samples)
        # the trunks and the leaves, each one nested object
        assert "CYCLES_USD_RENDER_INSTANCES placed 2 nested 2 (8 instances)" in render.output, (name, render.output[-400:])
        off = render(f"shadow_link_objects_{name}", linked(False, link, **options), size=(96, 96), samples=samples)
        difference = abs(on - off).max(axis=2)
        images[name] = on
        if name in ("sss", "emit"):  # the same on average
            assert abs(on.mean() - off.mean()) < 0.02 * off.mean() and difference.mean() < 0.02, \
                (name, on.mean(), off.mean(), difference.mean())
        else:
            assert difference.mean() < 2e-3 and (difference > 0.02).mean() < 0.01, \
                (name, difference.mean(), (difference > 0.02).mean())
    lighter = (images["forest_out"] - images["far"]).max(axis=2) > 0.05
    assert lighter.mean() > 0.02, ("the forest left out of the link casts no shadow on the ground", lighter.mean())
    same = abs(images["forest_only"] - images["far"]).max(axis=2)
    assert same.mean() < 0.01, ("the forest alone casts the shadows it casts with the rest", same.mean())


def test_nested_placements_turned_emissive_between_frames(render):
    """USD Nodes plan 37 › A3: the leaves' material turns emissive on frame 2. Their emitters (one per placement) are
    placed by the object manager, which a shader edit did not start: the light tree wrote them before its array (heap
    corruption) and the kernel looked them up at offset -1. Frame 2 after frame 1 in one session is frame 2 alone."""
    plain = 'color3f inputs:diffuseColor = (0.1, 0.9, 0.2)'
    glow = plain + '\n            color3f inputs:emissiveColor.timeSamples = { 1: (0, 0, 0), 2: (0.5, 2, 0.5) }'
    stage = nested_forest(True, False, False, False, False, False, False)
    assert plain in stage
    stage = stage.replace(plain, glow, 1)
    both = render("glow_on_both", stage, size=(96, 96), samples=16, frames="1-2")
    alone = render("glow_on_alone", stage, size=(96, 96), samples=16, frames="2")
    first = render("glow_on_first", stage, size=(96, 96), samples=16)
    assert both.mean() > 1.2 * first.mean(), ("the leaves glow on frame 2", both.mean(), first.mean())
    assert abs(both.mean() - alone.mean()) < 0.02 * alone.mean(), (both.mean(), alone.mean())


def test_many_prototypes_of_a_moving_instancer_between_frames(render):
    """USD Nodes plan 37 › C1: an instancer of many prototypes moves every frame. Its prototypes sync in parallel; the
    instancer's samples were cleared by a second sync of the instancer while another prototype read them under the
    scene lock (freed arrays; the AddressSanitizer build finds it). Frame 3 after frames 1-2 is frame 3 alone."""
    count = 12
    protos = "\n".join(f'''            def Cube "p{i}"
            {{
                double size = 0.6
                color3f[] primvars:displayColor = [({(i % 3) / 2}, {(i % 4) / 3}, 0.5)]
            }}''' for i in range(count))
    targets = ", ".join(f"</world/scatter/protos/p{i}>" for i in range(count))
    points = [(x - 3.5, y - 3.5, 0) for x in range(8) for y in range(8)]
    still = "[" + ", ".join(f"({x}, {y}, {z})" for x, y, z in points) + "]"
    stage = (HEADER % 1).replace("    metersPerUnit = 1\n", "    metersPerUnit = 1\n    startTimeCode = 1\n"
                                 "    endTimeCode = 3\n", 1) + f'''def Xform "world"
{{
    def PointInstancer "scatter"
    {{
        rel prototypes = [{targets}]
        int[] protoIndices = [{", ".join(str(i % count) for i in range(len(points)))}]
        point3f[] positions = {still}
        double3 xformOp:translate.timeSamples = {{ 1: (0, 0, 0), 2: (0.5, 0, 0), 3: (1, 0.5, 0) }}
        uniform token[] xformOpOrder = ["xformOp:translate"]
        def Scope "protos"
        {{
{protos}
        }}
    }}
    def DistantLight "sun"
    {{
        float inputs:intensity = 3
        bool inputs:normalize = 1
    }}
    def Camera "cam"
    {{
        float focalLength = 35
        float horizontalAperture = 36
        float verticalAperture = 36
        double3 xformOp:translate = (0, 0, 14)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }}
}}
'''
    every = render("prototypes_every", stage, size=(64, 64), samples=4, frames="1-3")
    alone = render("prototypes_alone", stage, size=(64, 64), samples=4, frames="3")
    difference = abs(every - alone).max(axis=2)
    assert every.mean() > 0.01 and difference.mean() < 1e-3 and (difference > 0.02).mean() < 0.005, \
        (every.mean(), difference.mean(), (difference > 0.02).mean())
def test_nesting_follows_a_shader_turned_emissive_without_the_light_tree(render):
    """USD Nodes plan 37 › D4: without the light tree emission cannot be nested (every triangle is listed), so leaves
    that turn emissive on frame 2 are expanded then; the decision was not made again for unchanged arrays (stale
    nesting: no light from them). Frame 2 after frame 1 is frame 2 alone."""
    plain = 'color3f inputs:diffuseColor = (0.1, 0.9, 0.2)'
    glow = plain + '\n            color3f inputs:emissiveColor.timeSamples = { 1: (0, 0, 0), 2: (0.5, 2, 0.5) }'
    arrays = "custom bool cycles:instance_arrays = 1"
    stage = nested_forest(True, False, False, False, False, False, False)
    assert plain in stage and arrays in stage
    stage = stage.replace(plain, glow, 1).replace(
        arrays, arrays + "\n        custom bool cycles:integrator:use_light_tree = 0", 1)
    both = render("no_tree_glow_both", stage, size=(96, 96), samples=16, frames="1-2")
    alone = render("no_tree_glow_alone", stage, size=(96, 96), samples=16, frames="2")
    assert abs(both.mean() - alone.mean()) < 0.02 * alone.mean(), (both.mean(), alone.mean())
    # the glowing leaves expanded (6 objects), the trunks still one nested chain of 2
    assert "placed 7 nested 1 (2 instances)" in render.output, render.output[-500:]


def test_more_placements_than_cycles_can_index_fail(render):
    """USD Nodes plan 37 › D3: the flattened placement index is an int: 50 000 × 50 000 = 2.5 billion placements
    read as "not nested" or shaded another placement. Now the render fails with a reason."""
    count = 50000
    points = "[" + ", ".join(f"({i % 250}, {i // 250}, 0)" for i in range(count)) + "]"
    indices = "[" + ", ".join("0" for _ in range(count)) + "]"
    stage = (HEADER % 1) + f'''def Xform "world"
{{
    def PointInstancer "outer"
    {{
        rel prototypes = </world/outer/protos/inner>
        int[] protoIndices = {indices}
        point3f[] positions = {points}
        def Scope "protos"
        {{
            def PointInstancer "inner"
            {{
                rel prototypes = </world/outer/protos/inner/protos/leaf>
                int[] protoIndices = {indices}
                point3f[] positions = {points}
                def Scope "protos"
                {{
                    def Cube "leaf"
                    {{
                        double size = 0.1
                    }}
                }}
            }}
        }}
    }}
''' + camera(35, (0, -50, 0), (0, 0, 0)) + "}\n"
    usd = render.folder / "too_many.usda"
    usd.write_text(stage)
    result = subprocess.run([render.path, str(usd), str(render.folder / "too_many.####.exr"), "--frames", "1",
                             "--resolution", "16x16", "--samples", "1", "--camera", "/world/cam", "--device",
                             render.device], capture_output=True, text=True, timeout=600, check=False)
    assert result.returncode != 0 and "more than Cycles can index" in result.stdout + result.stderr, \
        (result.returncode, result.stdout[-800:])


def test_scattered_instanceable_assets_nest(render):
    """A point instancer's instanceable prototype: its meshes are placed by native instancers, whose list of light link
    categories is there without any link. They are nested, not an object per placement."""
    stage = (HEADER % 1) + """class Xform "asset"
{
    def Mesh "tile"
    {
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-0.8, -0.8, 0), (0.8, -0.8, 0), (0.8, 0.8, 0), (-0.8, 0.8, 0)]
    }
}
def Xform "world"
{
    def PointInstancer "scatter"
    {
        rel prototypes = [</world/scatter/protos/tree>]
        int[] protoIndices = [0, 0, 0]
        point3f[] positions = [(-3, 0, 0), (0, 0, 0), (3, 0, 0)]
        def Scope "protos"
        {
            def Xform "tree"
            {
                def Xform "asset" (
                    instanceable = true
                    references = </asset>
                )
                {
                }
            }
        }
    }
    def DomeLight "sky"
    {
        float inputs:intensity = 1
    }
    def Camera "cam"
    {
        float focalLength = 25
        float horizontalAperture = 36
        float verticalAperture = 36
        double3 xformOp:translate = (0, 0, 10)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
}
"""
    image = render("scattered_assets", stage, size=(48, 48), samples=4)
    assert "CYCLES_USD_RENDER_INSTANCES placed 1 nested 1 (3 instances)" in render.output, render.output[-500:]
    assert image.mean() > 0.01



def test_small_instance_arrays_are_expanded(render):
    """An array of less than 16 instances is placed as objects: its own acceleration structure costs more time than it
    saves memory (31,175 of about 7 in a plant of Moana's: 41 s nested, 30 s expanded). The same image either way. The
    other tests nest them all (main sets CYCLES_NESTED_INSTANCES_MIN=1)."""
    def scatter(name, count, y):
        points = ", ".join(f"({(i % 8 - 3.5) * 0.9:.2f}, {y + i // 8 * 0.9:.2f}, 0)" for i in range(count))
        return f"""    def PointInstancer "{name}"
    {{
        rel prototypes = [</world/{name}/tile>]
        int[] protoIndices = [{", ".join("0" * count)}]
        point3f[] positions = [{points}]
{box("tile", 0, 0, 0, 0.3, 0.3, 0.1)}    }}
"""
    stage = (HEADER % 1) + f"""def Xform "world"
{{
{scatter("few", 15, -2)}{scatter("enough", 16, 1)}    def DomeLight "sky"
    {{
        float inputs:intensity = 1
    }}
    def Camera "cam"
    {{
        float focalLength = 35
        float horizontalAperture = 36
        float verticalAperture = 36
        double3 xformOp:translate = (0, 0, 10)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }}
}}
"""
    nested = render("small_arrays_nested", stage, size=(48, 48), samples=16)
    assert "INSTANCES placed 2 nested 2 (31 instances)" in render.output, render.output[-500:]
    minimum = os.environ.pop("CYCLES_NESTED_INSTANCES_MIN")
    try:
        image = render("small_arrays", stage, size=(48, 48), samples=16)
    finally:
        os.environ["CYCLES_NESTED_INSTANCES_MIN"] = minimum
    assert "INSTANCES placed 16 nested 1 (16 instances)" in render.output, render.output[-500:]
    difference = abs(image - nested).max(axis=2)
    assert image.mean() > 0.01 and difference.mean() < 2e-3, (image.mean(), difference.mean())


def test_linked_instanceable_assets_nest(render):
    """A native instance has its link categories on its instancer, an entry per instance. A link that takes in the whole
    stage gives every instance the same ones, which kept each prim of an instanceable asset an object per instance
    (Moana's plants). The same for all: an instance array, linked as a whole. Different ones (an instance left out of
    the lamp's shadows): objects. Both as the per-instance objects render, over a ground that shows the shadows."""
    trees = [f"/world/tree_{i}" for i in range(3)]

    def scene(arrays, collection, root, kind, targets):
        assets = "".join(f'''    def Xform "tree_{i}" (
        instanceable = true
        references = </asset>
    )
    {{
        double3 xformOp:translate = ({(i - 1) * 3}, 0, 0)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }}
''' for i in range(3))
        return (HEADER % 1).replace("    metersPerUnit = 1\n", '    metersPerUnit = 1\n    renderSettingsPrimPath = "/Render/settings"\n', 1) + f'''class Xform "asset"
{{
{box("leaf", 0, 0, 0, 0.8, 0.8, 0.05)}{box("stem", 0, 0, -1, 0.15, 0.15, 1)}}}
def Xform "world"
{{
{assets}{box("ground", 0, 0, -2.1, 8, 8, 0.1)}{box("far", 60, 60, 60, 1, 1, 1)}    def SphereLight "lamp" (
        prepend apiSchemas = ["CollectionAPI:{collection}"]
    )
    {{
        float inputs:intensity = 300
        float inputs:radius = 0.3
        double3 xformOp:translate = (0, -3, 6)
        uniform token[] xformOpOrder = ["xformOp:translate"]
        uniform bool collection:{collection}:includeRoot = {root}
        rel collection:{collection}:{kind} = [{", ".join(f"<{t}>" for t in targets)}]
    }}
    def DomeLight "sky"
    {{
        float inputs:intensity = 0.05
    }}
    def Camera "cam"
    {{
        float focalLength = 35
        float horizontalAperture = 36
        float verticalAperture = 36
        double3 xformOp:translate = (0, 0, 14)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }}
}}
def Scope "Render"
{{
    def RenderSettings "settings"
    {{
        rel camera = </world/cam>
        custom bool cycles:instance_arrays = {1 if arrays else 0}
    }}
}}
'''

    images = {}
    for name, nests, link in (("shadow", True, ("shadowLink", 1, "excludes", ["/world/far"])),
                              ("one_out", False, ("shadowLink", 1, "excludes", trees[:1])),
                              ("light", True, ("lightLink", 0, "includes", trees))):
        on = render(f"linked_assets_{name}", scene(True, *link), size=(96, 96), samples=16)
        nested = "CYCLES_USD_RENDER_INSTANCES placed 2 nested 2 (6 instances)" in render.output  # leaf and stem
        assert nested == nests, (name, render.output[-400:])
        off = render(f"linked_objects_{name}", scene(False, *link), size=(96, 96), samples=16)
        difference = abs(on - off).max(axis=2)
        assert difference.mean() < 2e-3 and (difference > 0.02).mean() < 0.01, \
            (name, difference.mean(), (difference > 0.02).mean())
        images[name] = on
    lighter = (images["one_out"] - images["shadow"]).max(axis=2) > 0.05
    assert lighter[:, :40].mean() > 0.01 and lighter[:, 56:].mean() < 0.002, \
        ("only the instance left out casts no shadow", lighter[:, :40].mean(), lighter[:, 56:].mean())
    ground = images["light"][4:12, 40:56].mean(), images["shadow"][4:12, 40:56].mean()
    # the ground has the sky alone: 0.05 on the default grey, 0.8 (and a little from the lit trees)
    assert abs(ground[0] - 0.04) < 0.003 and ground[1] > 0.1, ("the lamp lights the trees, not the ground", ground)


def random_forest(arrays: bool, leaf_random: float) -> str:
    """Two trees of a nested point instancer seen from above, each three leaves whose material's base colour is Object
    Info › Random (Cycles nodes), under a dome; the leaves carry primvars:cycles:random (USD Nodes plan 32 › A)."""
    stage = (HEADER % 1).replace("    metersPerUnit = 1\n",
                                 '    metersPerUnit = 1\n    renderSettingsPrimPath = "/Render/settings"\n', 1)
    leaf = ("int[] faceVertexCounts = [4]\n            int[] faceVertexIndices = [0, 1, 2, 3]\n"
            "            point3f[] points = [(-0.6, -0.6, 0), (0.6, -0.6, 0), (0.6, 0.6, 0), (-0.6, 0.6, 0)]")
    return stage + f"""def Xform "world"
{{
    def PointInstancer "forest"
    {{
        rel prototypes = [</world/forest/protos/tree>]
        int[] protoIndices = [0, 0]
        point3f[] positions = [(-3, 0, 0), (3, 0, 0)]
        float[] primvars:cycles:random = [0.25, 0.75] (interpolation = "vertex")
        def Scope "protos"
        {{
            def Xform "tree"
            {{
                def PointInstancer "leaves"
                {{
                    rel prototypes = [</world/forest/protos/tree/leaves/protos/leaf>]
                    int[] protoIndices = [0, 0, 0]
                    point3f[] positions = [(-1.2, 1.8, 0), (1.2, 1.8, 0), (0, -1.8, 0)]
                    float[] primvars:cycles:random = [{leaf_random}, {leaf_random}, {leaf_random}] (interpolation = "vertex")
                    def Scope "protos"
                    {{
                        def Mesh "leaf" (prepend apiSchemas = ["MaterialBindingAPI"])
                        {{
            {leaf}
                            rel material:binding = </world/random>
                        }}
                    }}
                }}
            }}
        }}
    }}
    def Material "random"
    {{
        token outputs:cycles:surface.connect = </world/random/bsdf.outputs:BSDF>
        def Shader "bsdf"
        {{
            uniform token info:id = "cycles_diffuse_bsdf"
            color3f inputs:color.connect = </world/random/info.outputs:Random>
            token outputs:BSDF
        }}
        def Shader "info"
        {{
            uniform token info:id = "cycles_object_info"
            float outputs:Random
        }}
    }}
    def DomeLight "sky"
    {{
        float inputs:intensity = 1
    }}
    def Camera "cam"
    {{
        float focalLength = 25
        float horizontalAperture = 36
        float verticalAperture = 36
        float2 clippingRange = (0.1, 100)
        double3 xformOp:translate = (0, 0, 12)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }}
    def Scope "Render"
    {{
        def RenderSettings "settings"
        {{
            custom bool cycles:instance_arrays = {1 if arrays else 0}
        }}
    }}
}}
"""


def test_instance_random_ids(render):
    """primvars:cycles:random gives each instance its Object Info Random (USD Nodes plan 32 › A: a host's own per-copy
    random, as Blender's): nested placements (the kernel reads it per level, the innermost wins) render as expanded
    objects do, and the values reach the image — leaves of random 0 are black, of random 1 white."""
    images = {}
    for leaf_random in (0.0, 1.0):
        on = render(f"random_arrays_{leaf_random}", random_forest(True, leaf_random), size=(64, 64), samples=16)
        off = render(f"random_objects_{leaf_random}", random_forest(False, leaf_random), size=(64, 64), samples=16)
        difference = abs(on - off).max(axis=2)
        assert difference.mean() < 2e-3 and (difference > 0.02).mean() < 0.01, \
            (leaf_random, difference.mean(), (difference > 0.02).mean())
        images[leaf_random] = on
    # the six leaves (about 3 % of the frame against the white dome) turn from black to white, nothing else changes
    leaves = (images[1.0] - images[0.0]).min(axis=2) > 0.5
    assert 40 < leaves.sum() < 400, f"the leaves' random reached the image ({leaves.sum()} leaf pixels changed)"


def write_cloud(path: Path) -> None:
    """A fog ball of radius 1 (5 cm voxels) whose density varies from voxel to voxel: a heterogeneous VDB volume."""
    import numpy as np
    import openvdb

    n = 20
    ijk = np.indices((2 * n, 2 * n, 2 * n)).transpose(1, 2, 3, 0) - n + 0.5
    inside = (ijk ** 2).sum(axis=3) < n * n
    noise = np.random.default_rng(7).uniform(0.5, 1.0, inside.shape)
    grid = openvdb.FloatGrid()
    grid.copyFromArray(np.where(inside, 2.0 * noise, 0.0).astype(np.float32), ijk=(-n, -n, -n))
    grid.name = "density"
    grid.transform = openvdb.createLinearTransform(voxelSize=1.0 / n)
    openvdb.write(str(path), grids=[grid])


def nested_clouds(arrays: bool, inside: bool = False) -> str:
    """Two clusters of a nested point instancer seen from above, the second turned and scaled, each three VDB clouds
    (two of them overlapping) over a white ground under a sun and a dome: the clouds' shadows on the ground. ``inside``:
    the camera is in the first cluster's third cloud (its volume stack starts there). The clouds are at slightly
    different heights: translated copies at one height have coplanar boundary faces, whose hits at one distance
    Cycles' volume stack misses (the second is skipped), as for expanded instances."""
    camera = "(-2.5, -1, 0.007)" if inside else "(0, 0, 14)"
    stage = HEADER % 1
    stage = stage.replace("    metersPerUnit = 1\n", '    metersPerUnit = 1\n    renderSettingsPrimPath = "/Render/settings"\n', 1)
    return stage + f"""def Xform "world"
{{
    def PointInstancer "field"
    {{
        rel prototypes = [</world/field/protos/cluster>]
        int[] protoIndices = [0, 0]
        point3f[] positions = [(-2.5, 0, 0), (2.5, 0, 0)]
        quath[] orientations = [(1, 0, 0, 0), (0.7071068, 0, 0, 0.7071068)]
        float3[] scales = [(1, 1, 1), (1.3, 1.3, 1.3)]
        def Scope "protos"
        {{
            def Xform "cluster"
            {{
                def PointInstancer "clouds"
                {{
                    rel prototypes = [</world/field/protos/cluster/clouds/protos/cloud>]
                    int[] protoIndices = [0, 0, 0]
                    point3f[] positions = [(-0.6, 0.8, 0.013), (0.6, 0.8, -0.021), (0, -1, 0.007)]
                    def Scope "protos"
                    {{
                        def Volume "cloud"
                        {{
                            rel field:density = </world/field/protos/cluster/clouds/protos/cloud/density>
                            def OpenVDBAsset "density"
                            {{
                                asset filePath = @./cloud.vdb@
                                token fieldName = "density"
                            }}
                        }}
                    }}
                }}
            }}
        }}
    }}
    def Mesh "ground"
    {{
        point3f[] points = [(-30, -30, -2), (30, -30, -2), (30, 30, -2), (-30, 30, -2)]
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        color3f[] primvars:displayColor = [(0.8, 0.8, 0.8)]
    }}
    def DistantLight "sun"
    {{
        float inputs:intensity = 3
        bool inputs:normalize = 1
        float3 xformOp:rotateXYZ = (30, 20, 0)
        uniform token[] xformOpOrder = ["xformOp:rotateXYZ"]
    }}
    def DomeLight "dome"
    {{
        float inputs:intensity = 0.3
    }}
    def Camera "cam"
    {{
        float focalLength = 35
        float horizontalAperture = 36
        float verticalAperture = 36
        double3 xformOp:translate = {camera}
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }}
}}

def Scope "Render"
{{
    def RenderSettings "settings"
    {{
        rel camera = </world/cam>
        custom bool cycles:instance_arrays = {1 if arrays else 0}
        custom bool cycles:integrator:use_adaptive_sampling = 0
    }}
}}
"""


EMBEDDED = """def Xform "world"
{
    def Mesh "ground"
    {
        point3f[] points = [(-5,-5,0),(5,-5,0),(5,5,0),(-5,5,0)]
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0,1,2,3]
    }
    def Material "orange"
    {
        token outputs:mtlx:surface.connect = </world/orange/pbr.outputs:out>
        def Shader "pbr"
        {
            uniform token info:id = "ND_standard_surface_surfaceshader"
            color3f inputs:base_color = (0.9, 0.4, 0.1)
            token outputs:out
        }
    }
    def PointInstancer "boxes"
    {
        rel prototypes = [</world/boxes/proto/box>]
        int[] protoIndices = [0, 0, 0, 0]
        point3f[] positions = [(-1.5,-1.5,0.5),(1.5,-1.5,0.5),(-1.5,1.5,0.5),(1.5,1.5,0.5)]
        def Scope "proto"
        {
            def Cube "box" (prepend apiSchemas = ["MaterialBindingAPI"])
            {
                double size = 1
                rel material:binding = </world/orange>
            }
        }
    }
    def DomeLight "sky"
    {
        float inputs:intensity = 0.5
    }
    def SphereLight "lamp"
    {
        float inputs:intensity = 30
        float inputs:radius = 0.5
        double3 xformOp:translate = (0, 0, 4)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
    def Camera "cam"
    {
        float focalLength = 35
        float horizontalAperture = 36
        float verticalAperture = 36
        float2 clippingRange = (0.1, 100)
        double3 xformOp:translate = (0, 0, 10)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
}
"""


def test_embedded_stage_renders_as_the_delegate(render):
    """HdCyclesStageScene (USD Nodes ADR 0087 › F2: USD proxies in Blender's Cycles): the stage's prims synced into a
    host's session by the delegate in embedded mode render as the delegate renders them itself — a point instancer of
    implicit cubes with a MaterialX material, a sphere light; the host (here cycles_usd_render) keeps the world: the
    dome is its own, the embedded delegate makes nothing of it."""
    import numpy as np

    usda = HEADER % 1 + EMBEDDED
    own = render("embedded_own", usda, size=(64, 64), samples=64)
    embedded = render("embedded_host", usda, size=(64, 64), samples=64, extra=("--embedded",))
    orange = (embedded[..., 0] > 0.1) & (embedded[..., 0] > 2 * embedded[..., 2])
    assert orange.sum() > 200, f"the instanced MaterialX boxes reached the image ({orange.sum()} orange pixels)"
    assert abs(float(own.mean()) - float(embedded.mean())) < 0.02 * max(float(own.mean()), 1e-3) + 0.002,         f"embedded {embedded.mean():.4f} against the delegate's own {own.mean():.4f}"
    assert float(np.abs(own - embedded).mean()) < 0.03, "the same image within noise"


def test_nested_volumes(render):
    """Volumes of nested placements (USD Nodes ADR 0082) render as the per-instance objects do: one VDB cloud object
    placed six times, each placement a volume of its own in the volume stack (two overlap), entered through its
    transform into the object's octree; shadows through them; a camera inside one (the volume stack from the
    camera)."""
    write_cloud(render.folder / "cloud.vdb")
    for name, inside in (("above", False), ("inside", True)):
        on = render(f"arrays_clouds_{name}", nested_clouds(True, inside), size=(96, 96), samples=64)
        placed = render.output
        off = render(f"objects_clouds_{name}", nested_clouds(False, inside), size=(96, 96), samples=64)
        expected = "placed 1 nested 1 (6 instances)"
        assert f"CYCLES_USD_RENDER_INSTANCES {expected}" in placed, (name, placed[-500:])
        assert 0.02 < on.mean() < 2.0, (name, on.mean())
        # random walks through the clouds: noise of 64 samples (no adaptive sampling), the same on average and in
        # each 12 x 12 block (a missed placement in the overlaps or in their shadows moved blocks by 0.05)
        blocks = abs((on - off).mean(axis=2).reshape(8, 12, 8, 12).mean(axis=(1, 3)))  # a bias, not the noise
        assert abs(on.mean() - off.mean()) < 0.005 * off.mean() and blocks.max() < 0.01, \
            (name, on.mean(), off.mean(), blocks.max())

def unbound_cloud(color: str) -> str:
    """A VDB cloud without a material (Cycles' default volume) before a white dome, its colour ``color`` in the render
    settings (an authored ``cycles:volume:default_color``, or "" for none)."""
    setting = f"        custom {color}\n" if color else ""
    return HEADER.replace("    metersPerUnit = %s\n", '    metersPerUnit = 1\n    renderSettingsPrimPath = "/Render/settings"\n') \
        + 'def Xform "world"\n{\n' + camera(50, (0, -6, 0), (0, 0, 0)) + """    def DomeLight "sky"
    {
        float inputs:intensity = 1
    }
    def Volume "cloud"
    {
        rel field:density = </world/cloud/density>
        def OpenVDBAsset "density"
        {
            asset filePath = @./cloud.vdb@
            token fieldName = "density"
        }
    }
}

def Scope "Render"
{
    def RenderSettings "settings"
    {
        rel camera = </world/cam>
""" + setting + """    }
}
"""


def test_default_volume_color_as_a_string(render):
    """Plan 37 › C11 (USD Nodes): ``cycles:volume:default_color`` as Blender's Hydra API passes it, the string "r g b",
    colours an unbound volume as the colour does (it became white)."""
    write_cloud(render.folder / "cloud.vdb")
    white = render("cloud_white", unbound_cloud(""), size=(48, 48), samples=64)
    typed = render("cloud_red", unbound_cloud("color3f cycles:volume:default_color = (1, 0.1, 0.1)"), size=(48, 48),
                   samples=64)
    text = render("cloud_red_text", unbound_cloud('string cycles:volume:default_color = "1 0.1 0.1"'), size=(48, 48),
                  samples=64)
    middle = (slice(16, 32), slice(16, 32))
    assert white[middle][..., 1].mean() > 1.5 * typed[middle][..., 1].mean(), "a red cloud keeps less green"
    assert abs(text[middle].mean(axis=(0, 1)) - typed[middle].mean(axis=(0, 1))).max() < 0.03, \
        (text[middle].mean(axis=(0, 1)), typed[middle].mean(axis=(0, 1)))


def many_linked_cubes(count: int) -> str:
    """``count`` cubes in a row along x (centres 2 i + 1), each lit only by its own sphere light above it (a light link
    each: ``count`` link categories), seen from high above with a wide, flat frame that holds them all."""
    body = camera(50, (count, -0.5, 3 * count), (count, 0, 0), aperture=(36, 1.8))  # Z up: not straight down
    for i in range(count):
        x = 2 * i + 1
        body += box(f"cube{i}", x, 0, 0, 0.6, 0.6, 0.6) + f"""    def SphereLight "lamp{i}" (
        prepend apiSchemas = ["CollectionAPI:lightLink"]
    )
    {{
        float inputs:intensity = 300
        float inputs:radius = 0.1
        double3 xformOp:translate = ({x}, 0, 2)
        uniform token[] xformOpOrder = ["xformOp:translate"]
        uniform bool collection:lightLink:includeRoot = 0
        rel collection:lightLink:includes = </world/cube{i}>
    }}
"""
    return HEADER % 1 + 'def Xform "world"\n{\n' + body + "}\n"


def test_more_light_link_sets_than_cycles_holds(render):
    """Plan 37 › C11 (USD Nodes): 66 cubes each lit by its own light need 67 receiver sets, Cycles holds 64 — the three
    past it keep the default set (dark: every light here is linked), with a warning; their index was past the
    kernel's masks and the light tree's arrays. The other 63 are lit."""
    count = 66
    image = render("many_links", many_linked_cubes(count), size=(1320, 66), samples=8).mean(axis=2)
    assert "linking sets" in render.errors, render.errors[-500:]
    row = image[image.shape[0] // 2]
    width = 36 / 50 * (3 * count - 0.6)  # what the frame holds at the cubes' tops, in scene units
    values = []
    for i in range(count):
        column = int((2 * i + 1 - count) / width * image.shape[1] + image.shape[1] / 2)
        values.append(float(row[column - 1:column + 2].mean()))
    lit, dark = sum(v > 0.05 for v in values), sum(v < 0.005 for v in values)
    assert (lit, dark) == (count - 3, 3), (lit, dark, [round(v, 3) for v in values])


def diced_ball(place: str = "(0, 0, 0)", eye: str = "(0, 0, 5)", settings: str = "", ball: str = "(0, 0, 0)",
               swell: bool = False) -> str:
    """A cube smoothed into a ball by Adaptive Subdivision, its triangles' edges glowing: the finer it is split, the
    brighter the picture. ``place`` moves the ball and the cameras together, ``eye`` the camera "cam" and ``ball`` the
    ball inside that (values or time samples), ``swell`` its points a little at frame 2, which splits it again; "near"
    and "far" are cameras for the Dicing Camera setting, "away" looks the other way."""
    def moved(value: str) -> str:
        return f"translate.timeSamples = {value}" if value.startswith("{") else f"translate = {value}"

    def lens(name: str, position: str, turn: int = 0) -> str:
        return f"""    def Camera "{name}"
    {{
        float focalLength = 50
        float horizontalAperture = 36
        float verticalAperture = 36
        float2 clippingRange = (0.1, 100000)
        double3 xformOp:{moved(position)}
        float xformOp:rotateY = {turn}
        uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateY"]
    }}
"""

    def cube(size: float) -> str:
        return "[" + ", ".join(f"({x * size}, {y * size}, {z * size})" for y, z in ((-1, 1), (1, 1), (1, -1), (-1, -1))
                               for x in (-1, 1)) + "]"

    points = f"points.timeSamples = {{ 1: {cube(1)}, 2: {cube(1.01)} }}" if swell else f"points = {cube(1)}"
    return (HEADER % 1).replace("    metersPerUnit", '    renderSettingsPrimPath = "/Render/settings"\n'
                                                     "    metersPerUnit", 1) + f"""def Xform "world"
{{
    double3 xformOp:{moved(place)}
    uniform token[] xformOpOrder = ["xformOp:translate"]
{lens("cam", eye)}{lens("near", "(0, 0, 5)")}{lens("far", "(0, 0, 40)")}{lens("away", "(0, 0, 5)", 180)}    def Mesh "ball" (
        prepend apiSchemas = ["MaterialBindingAPI"]
    )
    {{
        int[] faceVertexCounts = [4, 4, 4, 4, 4, 4]
        int[] faceVertexIndices = [0, 1, 3, 2, 2, 3, 5, 4, 4, 5, 7, 6, 6, 7, 1, 0, 1, 7, 5, 3, 6, 0, 2, 4]
        point3f[] {points}
        uniform token subdivisionScheme = "catmullClark"
        bool primvars:cycles:object:use_adaptive_subdivision = 1 (interpolation = "constant")
        float primvars:cycles:object:dicing_rate = 4 (interpolation = "constant")
        rel material:binding = </world/mat>
        double3 xformOp:{moved(ball)}
        float3 xformOp:rotateXYZ = (25, 35, 0)
        uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateXYZ"]
    }}
    def Material "mat"
    {{
        token outputs:cycles:surface.connect = </world/mat/glow.outputs:emission>
        def Shader "edges"
        {{
            uniform token info:id = "cycles_wireframe"
            float inputs:size = 0.005
            float outputs:fac
        }}
        def Shader "glow"
        {{
            uniform token info:id = "cycles_emission"
            color3f inputs:color = (1, 1, 1)
            float inputs:strength.connect = </world/mat/edges.outputs:fac>
            token outputs:emission
        }}
    }}
}}
def Scope "Render"
{{
    def RenderSettings "settings"
    {{
        {settings}
    }}
}}
"""


def test_adaptive_subdivision_is_measured_from_the_render_camera(render):
    """The Dicing Rate is in pixels of the render camera (cycles_usd_render never told Cycles which: every mesh was
    split for a camera of 1024 x 512 pixels at the origin). A ball and its camera 1000 units away are split as at the
    origin, a larger image splits finer, and a mesh split again in frame 2 of a run is split for that frame's camera."""
    def split(name, stage, size=(96, 96), **options):
        return render(f"dicing_{name}", stage, size=size, samples=16, **options)

    near = split("origin", diced_ball())
    away = split("away", diced_ball("(1000, 0, 0)"))
    assert near.mean() > 0.01, near.mean()
    assert abs(away.mean() / near.mean() - 1) < 0.05, (near.mean(), away.mean())
    large = split("large", diced_ball("(1000, 0, 0)"), size=(384, 384))
    assert large.mean() > 2 * away.mean(), (away.mean(), large.mean())

    # The render settings' window: cropped to the image's 2:1, the ball is twice as large as fitted into it, so are
    # its pixels: split as in the image twice as high.
    crop = split("crop", diced_ball(settings='token aspectRatioConformPolicy = "cropAperture"'), size=(192, 96))
    whole = split("whole", diced_ball(), size=(192, 192))
    assert abs(crop[:, 48:144].mean() / whole[48:144, 48:144].mean() - 1) < 0.05, "the window of the render settings"

    coming = diced_ball(eye="{ 1: (0, 0, 40), 2: (0, 0, 5) }", swell=True)
    run, alone = split("run", coming, frames="1-2").mean(), split("alone", coming, frames="2").mean()
    assert abs(run / alone - 1) < 0.02, ("the camera of each frame", run, alone)


def test_dicing_camera_and_offscreen_scale(render):
    """Dicing Camera (cycles:dicing_camera) and Offscreen Scale (cycles:offscreen_dicing_scale) in final frames: split
    for another camera eight times as far, for one that looks away (behind it: coarser with the scale), and as without
    the setting for one that stands where the render camera does or does not exist."""
    def split(name, settings):
        return render(f"dicing_camera_{name}", diced_ball("(1000, 0, 0)", settings=settings), size=(96, 96),
                      samples=16).mean()

    plain = split("none", "")
    same = split("same", 'string cycles:dicing_camera = "/world/near"')
    missing = split("missing", 'string cycles:dicing_camera = "/world/nothing"')
    assert abs(same / plain - 1) < 1e-3 and abs(missing / plain - 1) < 1e-3, (plain, same, missing)
    far = split("far", 'string cycles:dicing_camera = "/world/far"')
    assert far < 0.5 * plain, (plain, far)
    away = 'string cycles:dicing_camera = "/world/away"\n        float cycles:offscreen_dicing_scale = '
    fine, coarse = split("away_1", away + "1"), split("away_8", away + "8")
    assert abs(fine / plain - 1) < 0.05 and coarse < 0.5 * plain, (plain, fine, coarse)


def test_adaptive_space_object(render):
    """Blender's Adaptive Space Object: edges of a length in the object's space. The camera and the ball's place and size
    neither change the split nor start a new one, the render's Dicing Rate multiplies the length, a mesh without a
    subdivision scheme is split flat, displacement works on it, and an instancer's placements share one split."""
    import numpy as np

    rate = "        float primvars:cycles:object:dicing_rate = 4"
    space = """        token primvars:cycles:object:adaptive_space = "object" (interpolation = "constant")
        float primvars:cycles:object:adaptive_object_edge_length = 0.1 (interpolation = "constant")
"""

    def ball(length=None, **settings):
        stage = diced_ball(**settings)
        assert rate in stage
        stage = stage.replace(rate, space + rate, 1)
        return stage if length is None else stage.replace("edge_length = 0.1", f"edge_length = {length}", 1)

    def seen(name, stage, frames="1", **options):
        return render(f"space_{name}", stage, size=(96, 96), samples=16, frames=frames, extra=("--stats",), **options)

    def splits():
        return render.output.count("(tessellation and tangents)")

    near, far = (seen(name, ball(settings=f'string cycles:dicing_camera = "/world/{name}"')) for name in ("near", "far"))
    assert near.mean() > 0.01 and np.abs(near - far).max() < 1e-4, ("the camera's", near.mean(), far.mean())
    coarse, half = (seen(name, stage).mean() for name, stage in
                    (("rate", ball(settings="float cycles:dicing_rate = 2")), ("length", ball(0.2))))
    assert coarse < 0.7 * near.mean() and abs(coarse / half - 1) < 0.01, ("the rate", near.mean(), coarse, half)

    moving = ball(eye="{ 1: (0, 0, 20), 2: (0, 0, 10), 3: (0, 0, 5) }", ball="{ 1: (3, 0, 0), 2: (1, 0, 0), 3: (0, 0, 0) }")
    order = 'uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateXYZ"]'
    assert order in moving
    moving = moving.replace(order, "float3 xformOp:scale.timeSamples = { 1: (3, 3, 3), 3: (1, 1, 1) }\n        "
                            + order.replace('XYZ"', 'XYZ", "xformOp:scale"'), 1)
    run = seen("run", moving, "1-3")
    assert splits() == 1, ("a move starts a split", splits())
    assert np.abs(run - near).max() < 1e-4, ("the place's", run.mean(), near.mean())

    flat = ball().replace('subdivisionScheme = "catmullClark"', 'subdivisionScheme = "none"', 1)
    off = flat.replace("use_adaptive_subdivision = 1", "use_adaptive_subdivision = 0", 1)
    split, plain = seen("flat", flat).mean(), seen("flat_off", off).mean()
    assert split > 3 * plain, ("without a scheme", split, plain)

    bumps = """        token outputs:cycles:displacement.connect = </world/mat/bumps.outputs:displacement>
        uniform token config:cycles:displacement_method = "true"
        def Shader "noise"
        {
            uniform token info:id = "cycles_noise_texture"
            float inputs:scale = 4
            float outputs:fac
        }
        def Shader "bumps"
        {
            uniform token info:id = "cycles_displacement"
            float inputs:height.connect = </world/mat/noise.outputs:fac>
            float inputs:midlevel = 0
            float inputs:scale = 1
            vector3f outputs:displacement
        }
"""
    grown = seen("displaced", ball().replace("        token outputs:cycles:surface", bumps + "        token outputs:cycles:surface", 1))
    covered = [int((picture.max(axis=2) > 0).sum()) for picture in (near, grown)]
    assert covered[1] > 1.1 * covered[0], ("displacement", covered)

    places = ", ".join(f"({x}, {y}, {-3 * z})" for z in range(5) for x in range(-4, 5, 2) for y in range(-4, 5, 2))
    for name, text in (("object", ball(eye="{ 1: (0, 0, 40), 2: (0, 0, 20), 3: (0, 0, 15) }")),
                       ("pixel", diced_ball(eye="{ 1: (0, 0, 40), 2: (0, 0, 20), 3: (0, 0, 15) }"))):
        start, end = text.index('    def Mesh "ball"'), text.index('    def Material "mat"')
        forest = text[:start] + f"""    def PointInstancer "forest"
    {{
        rel prototypes = </world/forest/ball>
        int[] protoIndices = {[0] * 125}
        point3f[] positions = [{places}]
{text[start:end]}    }}
""" + text[end:]
        picture = seen(f"forest_{name}", forest, "1-3")
        assert "placed 1 nested 1 (125 instances)" in render.output, (name, render.output[-600:])
        assert picture.mean() > 0.01 and splits() == (1 if name == "object" else 3), (name, picture.mean(), splits())


def test_a_split_too_fine_is_an_error(render):
    """Edges far too short for the size of a mesh (easy with Adaptive Space Object: a length in the units of the mesh)
    give more triangles than an int can index: an error that names the mesh. The counts wrapped around, and Cycles ran
    out of memory without saying why, or wrote outside of the arrays (a crash)."""
    size, per_side = 10, 30
    points = ", ".join(f"({x * size}, {y * size}, 0)" for y in range(per_side + 1) for x in range(per_side + 1))
    corners = ", ".join(str(y * (per_side + 1) + x + c) for y in range(per_side) for x in range(per_side)
                        for c in (0, 1, per_side + 2, 0, per_side + 2, per_side + 1))
    usd = render.folder / "too_fine.usda"
    usd.write_text(HEADER % 1 + f"""def Xform "world"
{{
    def Mesh "huge"
    {{
        int[] faceVertexCounts = {[3] * 2 * per_side ** 2}
        int[] faceVertexIndices = [{corners}]
        point3f[] points = [{points}]
        uniform token subdivisionScheme = "none"
        bool primvars:cycles:object:use_adaptive_subdivision = 1 (interpolation = "constant")
        token primvars:cycles:object:adaptive_space = "object" (interpolation = "constant")
        float primvars:cycles:object:adaptive_object_edge_length = 0.0001 (interpolation = "constant")
    }}
""" + camera(35, (0, -5, 5), (0, 0, 0)) + "}\n")
    result = subprocess.run([render.path, str(usd), str(render.folder / "too_fine.####.exr"), "--frames", "1",
                             "--resolution", "16x16", "--samples", "1", "--camera", "/world/cam", "--device",
                             render.device], capture_output=True, text=True, timeout=600, check=False)
    output = result.stdout + result.stderr
    assert result.returncode != 0 and "Out of memory" in output and "/world/huge" in output, \
        (result.returncode, output[-800:])


def test_a_custom_lens_is_split_by_the_projection(render):
    """A camera with a custom lens (an OSL camera shader: the shipped Physical Lens, without distortion the same picture
    as the projection) splits as the camera without it. Twice as fine in a square image, more in a wide one, before."""
    if render.device not in ("CPU", "OPTIX"):
        return  # no OSL cameras there
    shader = render.folder / "lens.osl"
    shader.write_text((HERE.parent / "resources" / "osl" / "hdcycles_physical_lens.osl").read_text(encoding="utf-8"),
                      encoding="utf-8")
    plain, start = diced_ball(), '    def Camera "cam"\n    {\n'
    assert start in plain
    lens = plain.replace(start, start + f"""        string primvars:cycles:camera:custom_script = "{shader.as_posix()}"
        float primvars:cycles:camera:script:focal_length = 50
""", 1)
    without, with_lens = (render(f"custom_lens_{name}", stage, size=(160, 96), samples=16).mean()
                          for name, stage in (("without", plain), ("with", lens)))
    assert without > 0.01 and abs(with_lens / without - 1) < 0.03, (without, with_lens)


def test_frames_of_a_run_are_split_as_alone(render):
    """In final frames a mesh is split for each frame's camera and its own place, as when the frame is rendered alone:
    a camera that comes to a still ball, a ball that comes to a still camera, both far away with a ball that changes
    its shape. Each run kept the split of its first frame, or the place of it."""
    cases = {"camera": diced_ball(eye="{ 1: (0, 0, 40), 2: (0, 0, 20), 3: (0, 0, 5) }"),
             "ball": diced_ball(ball="{ 1: (0, 0, -35), 2: (0, 0, -15), 3: (0, 0, 0) }"),
             "shape": diced_ball("{ 1: (0, 0, 0), 2: (1000, 0, 0), 3: (1000, 0, 0) }", swell=True)}
    for name, stage in cases.items():
        run, alone = (render(f"split_{name}_{kind}", stage, size=(96, 96), samples=16, frames=frames).mean()
                      for kind, frames in (("run", "1-3"), ("alone", "3")))
        assert alone > 0.01 and abs(run / alone - 1) < 0.02, (name, run, alone)


def test_a_mesh_split_again_is_shaded_as_alone(render):
    """What Cycles derives from the split mesh (the tangents of a normal map, the place and normal before displacement)
    is made anew with each split: a run whose camera comes near, against its last frame alone, pixel by pixel. They
    stayed the ones of the split before, so a normal map or a displaced surface was wrong from the second frame on."""
    import numpy as np

    coming = diced_ball(eye="{ 1: (0, 0, 20), 2: (0, 0, 10), 3: (0, 0, 5) }")
    uvs = ", ".join(["(0, 0), (1, 0), (1, 1), (0, 1)"] * 6)
    points, mat = "        uniform token subdivisionScheme", coming.index('    def Material "mat"')
    coming = coming[:mat].replace(points, f"        texCoord2f[] primvars:st = [{uvs}] "
                                          f'(interpolation = "faceVarying")\n{points}', 1) + coming[mat:]
    start, end = coming.index('        def Shader "edges"'), coming.index('        def Shader "glow"')

    def shown(nodes, normal, terminal=""):
        """The ball glows in the colours of ``normal``."""
        seen = f"""        def Shader "seen"
        {{
            uniform token info:id = "cycles_vector_math"
            token inputs:math_type = "multiply_add"
            vector3f inputs:vector1.connect = </world/mat/{normal}.outputs:normal>
            vector3f inputs:vector2 = (0.5, 0.5, 0.5)
            vector3f inputs:vector3 = (0.5, 0.5, 0.5)
            vector3f outputs:vector
        }}
"""
        text = coming[:start] + nodes + seen + coming[end:]
        text = text.replace("color3f inputs:color = (1, 1, 1)", "color3f inputs:color.connect = </world/mat/seen.outputs:vector>")
        text = text.replace("float inputs:strength.connect = </world/mat/edges.outputs:fac>", "float inputs:strength = 1")
        return text.replace("        token outputs:cycles:surface.connect", terminal + "        token outputs:cycles:surface.connect", 1)

    cases = {"normal_map": shown("""        def Shader "map"
        {
            uniform token info:id = "cycles_normal_map"
            color3f inputs:color = (0.85, 0.6, 0.8)
            vector3f outputs:normal
        }
""", "map"), "displacement": shown("""        def Shader "place"
        {
            uniform token info:id = "cycles_geometry"
            point3f outputs:position
            vector3f outputs:normal
        }
        def Shader "noise"
        {
            uniform token info:id = "cycles_noise_texture"
            point3f inputs:vector.connect = </world/mat/place.outputs:position>
            float inputs:scale = 4
            float outputs:fac
        }
        def Shader "bumps"
        {
            uniform token info:id = "cycles_displacement"
            float inputs:height.connect = </world/mat/noise.outputs:fac>
            float inputs:scale = 0.4
            vector3f outputs:displacement
        }
""", "place", """        uniform token config:cycles:displacement_method = "both"
        token outputs:cycles:displacement.connect = </world/mat/bumps.outputs:displacement>
""")}
    for name, stage in cases.items():
        run, alone = (render(f"shaded_{name}_{kind}", stage, size=(96, 96), samples=16, frames=frames)
                      for kind, frames in (("run", "1-3"), ("alone", "3")))
        assert alone.std() > 0.05, (name, "no picture of the normals", alone.mean(), alone.std())
        assert (off := float(np.abs(run - alone).mean())) < 1e-4, (name, off)


def test_only_what_changes_the_split_splits_again(render):
    """How often a run of three frames splits (--stats): each frame for a camera that moves; once for a still one, and
    once when a Dicing Camera stands still, however the render camera moves (the way to keep detail and render time
    steady over a shot)."""
    coming = "{ 1: (0, 0, 20), 2: (0, 0, 10), 3: (0, 0, 5) }"
    steady = 'string cycles:dicing_camera = "/world/near"'
    flat = diced_ball(eye=coming, settings=steady).replace("float focalLength = 50", "float focalLength.timeSamples = "
                                                           "{ 1: 50, 3: 35 }", 1)
    flat = flat.replace('def Camera "near"\n    {\n', 'def Camera "near"\n    {\n        token projection = '
                                                      '"orthographic"\n', 1)
    assert "timeSamples = { 1: 50" in flat and "orthographic" in flat
    for name, stage, expected in (("moving", diced_ball(eye=coming), 3), ("still", diced_ball(), 1),
                                  ("steady", diced_ball(eye=coming, settings=steady), 1), ("flat", flat, 1)):
        render(f"splits_{name}", stage, size=(64, 64), samples=1, frames="1-3", extra=("--stats",))
        assert (count := render.output.count("(tessellation and tangents)")) == expected, (name, count, expected)


def test_viewers_do_not_split_again(render):
    """The same moves in a viewer (viewer_frames.py: USD's imaging engine and the Hydra plugin, no window and no GPU):
    a camera or a ball that comes near keeps the split of frame 1. A ball split again anyway, because its shape
    changes, is split for the place it has then. Needs the plugin beside the renderer and USD's Python modules."""
    import numpy as np
    import OpenImageIO as oiio

    plugin = next((folder / "hydra" for folder in Path(render.path).parents[:2]
                   if (folder / "hydra" / "plugInfo.json").is_file()), None)
    python = f"python{sys.version_info.major}.{sys.version_info.minor}/site-packages"
    modules = next((folder for name in ("site-packages", "python", python)
                    if ((folder := render.lib / "usd" / "lib" / name) / "pxr" / "UsdAppUtils").is_dir()), None)
    if plugin is None or modules is None:
        print("NOTE test_viewers_do_not_split_again: no Hydra plugin beside the renderer, or no USD Python modules")
        return
    environment = dict(os.environ, PXR_PLUGINPATH_NAME=str(plugin), CYCLES_DEVICE="CPU",
                       PYTHONPATH=os.pathsep.join([str(modules), os.environ.get("PYTHONPATH", "")]))

    def last(name, stage, *frames):
        usd = render.folder / f"viewer_{name}.usda"
        usd.write_text(stage)
        image = render.folder / f"viewer_{name}_{len(frames)}.exr"
        result = subprocess.run([sys.executable, str(HERE / "viewer_frames.py"), str(usd), str(image), *frames],
                                capture_output=True, text=True, timeout=600, check=False, env=environment)
        assert result.returncode == 0 and image.is_file(), f"{name}: {result.stdout[-1500:]}\n{result.stderr[-1500:]}"
        return float(np.asarray(oiio.ImageBuf(str(image)).get_pixels(oiio.FLOAT))[..., :3].mean())

    for name, stage in (("camera", diced_ball(eye="{ 1: (0, 0, 40), 2: (0, 0, 5) }")),
                        ("ball", diced_ball(ball="{ 1: (0, 0, -35), 2: (0, 0, 0) }"))):
        run, alone = last(name, stage, "1", "2"), last(name, stage, "2")
        assert run < 0.5 * alone, (name, "split again", run, alone)
    shape = diced_ball("{ 1: (0, 0, 0), 2: (1000, 0, 0) }", swell=True)
    run, alone = last("shape", shape, "1", "2"), last("shape", shape, "2")
    assert abs(run / alone - 1) < 0.05, ("its present place", run, alone)


def test_render_products(render):
    """--products (USD Nodes plan 33 › H2): one render, every RenderProduct of the stage's settings written to its own
    productName (husk's frame tokens) with its own RenderVars — the beauty alone as plain RGBA, the IDs as a
    multilayer EXR; --skip-existing skips a frame only when every product exists."""
    import numpy as np
    import OpenImageIO as oiio

    folder = render.folder.as_posix()
    stage = id_stage().replace("    metersPerUnit = 1\n",
                               '    metersPerUnit = 1\n    renderSettingsPrimPath = "/Render/settings"\n', 1)
    stage += f"""
def Scope "Render"
{{
    def RenderSettings "settings"
    {{
        rel camera = </world/cam>
        rel products = [</Render/beauty>, </Render/ids>]
    }}
    def RenderProduct "beauty"
    {{
        token productName = "{folder}/products_beauty.$F4.exr"
        rel orderedVars = </Render/beauty/color>
        def RenderVar "color"
        {{
            uniform string sourceName = "color"
        }}
    }}
    def RenderProduct "ids"
    {{
        token productName = "{folder}/products_ids.<F3>.exr"
        rel orderedVars = [</Render/ids/primId>, </Render/ids/instanceId>]
        def RenderVar "primId"
        {{
            uniform token dataType = "int"
            uniform string sourceName = "primId"
        }}
        def RenderVar "instanceId"
        {{
            uniform token dataType = "int"
            uniform string sourceName = "instanceId"
        }}
    }}
}}
"""
    usd = render.folder / "products.usda"
    usd.write_text(stage)
    command = [render.path, str(usd), "--products", "--frames", "7", "--resolution", "96x54", "--samples", "4",
               "--camera", "/world/cam", "--device", render.device]
    result = subprocess.run(command, capture_output=True, text=True, timeout=600, check=False)
    beauty, ids = render.folder / "products_beauty.0007.exr", render.folder / "products_ids.007.exr"
    assert beauty.is_file() and ids.is_file(), f"{result.stdout[-2000:]}\n{result.stderr[-2000:]}"
    assert list(oiio.ImageBuf(str(beauty)).spec().channelnames) == ["R", "G", "B", "A"]
    buffer = oiio.ImageBuf(str(ids))
    names = list(buffer.spec().channelnames)
    assert sorted(names) == ["ViewLayer.Instance ID.X", "ViewLayer.Prim ID.X"], names  # EXR sorts its channels
    instance = np.asarray(buffer.get_pixels(oiio.FLOAT))[..., names.index("ViewLayer.Instance ID.X")]
    assert round(float(instance[27, 73])) == 2 and round(float(instance[5, 50])) == -1, "the IDs, from this render"

    again = subprocess.run(command + ["--skip-existing"], capture_output=True, text=True, timeout=600, check=False)
    assert "CYCLES_USD_RENDER_SKIP frame 7" in again.stdout, again.stdout[-1000:]
    ids.unlink()
    third = subprocess.run(command + ["--skip-existing"], capture_output=True, text=True, timeout=600, check=False)
    assert "CYCLES_USD_RENDER_SKIP" not in third.stdout and ids.is_file(), "a missing product renders the frame"


def products_stage(folder: str, products: dict[str, list[str]]) -> str:
    """``id_stage`` with a RenderProduct per (productName, its RenderVars' source names)."""
    stage = id_stage().replace("    metersPerUnit = 1\n",
                               '    metersPerUnit = 1\n    renderSettingsPrimPath = "/Render/settings"\n', 1)
    prims, targets = "", []
    for index, (name, sources) in enumerate(products.items()):
        targets.append(f"</Render/p{index}>")
        variables = "".join(f'''        def RenderVar "{source}"
        {{
            uniform string sourceName = "{source}"
        }}
''' for source in sources)
        ordered = ", ".join(f"</Render/p{index}/{source}>" for source in sources)
        prims += f'''    def RenderProduct "p{index}"
    {{
        token productName = "{folder}/{name}"
        rel orderedVars = [{ordered}]
{variables}    }}
'''
    return stage + f'''
def Scope "Render"
{{
    def RenderSettings "settings"
    {{
        rel camera = </world/cam>
        rel products = [{", ".join(targets)}]
    }}
{prims}}}
'''


def test_path_maps_for_a_mixed_farm(render):
    """USD Nodes plan 38 › E: a job written on one machine (its project at P:/__farm_project__, a path that exists
    nowhere) renders where the project is elsewhere — --path-map, either slash and letter case, --path-map-file, the
    CYCLES_USD_PATH_MAP environment variable; ${NAME} in an asset path; --search-path. Without a map it cannot find
    the camera's layer and fails. The asset's texture, relative to it, resolves where it was mapped to. Folders whose
    names hold `=` on both sides (a mixed farm maps both ways): --path-map splits where TO exists here, and a map from
    --path-map-file reaches the resolver as it was given. The folders a job names are mapped too: --texture-cache-path
    (the .tx files go where it maps to) and --search-path."""
    import json

    project = render.folder / "pm_project"
    project.mkdir(exist_ok=True)
    (project / "pm_grey.png").write_bytes((render.folder / "grey128.png").read_bytes())  # only here: anchored right
    textured = PREVIEW % {"diffuse": "color3f inputs:diffuseColor.connect = </world/mat/texture.outputs:rgb>",
                          "color_space": 'token inputs:sourceColorSpace = "raw"'}
    (project / "plane.usda").write_text(plane(textured.replace("@./grey128.png@", "@./pm_grey.png@")))
    (project / "searched.usda").write_text((project / "plane.usda").read_text())
    here = project.as_posix()

    def shot(layer: str) -> str:
        return f'#usda 1.0\n(\n    subLayers = [@{layer}@]\n    defaultPrim = "world"\n    upAxis = "Z"\n' \
               f'    metersPerUnit = 1\n)\n'

    stage = shot("P:/__farm_project__/plane.usda")
    try:
        render("pm_none", stage)
    except AssertionError:
        pass
    else:
        raise AssertionError("without a map the layer cannot be found (no camera, no image)")
    values = {
        "map": middle(render("pm_map", stage, extra=("--path-map", f"P:/__farm_project__={here}"))),
        "case": middle(render("pm_case", stage, extra=("--path-map", f"p:\\__FARM_project__\\={here}"))),
    }
    map_file = render.folder / "pm_map.json"
    map_file.write_text(json.dumps({"P:/__farm_project__": here, "P:/": "/nowhere"}))
    values["file"] = middle(render("pm_file", stage, extra=("--path-map-file", str(map_file))))
    os.environ["CYCLES_USD_PATH_MAP"] = f"P:/__farm_project__={here}\n"
    os.environ["CYCLES_TEST_PROJECT"] = here
    try:
        values["environment"] = middle(render("pm_env", stage))
        values["variable"] = middle(render("pm_var", shot("${CYCLES_TEST_PROJECT}/plane.usda")))
    finally:
        del os.environ["CYCLES_USD_PATH_MAP"], os.environ["CYCLES_TEST_PROJECT"]
    values["search"] = middle(render("pm_search", shot("searched.usda"), extra=("--search-path", here)))
    project_map = ("--path-map", f"P:/__farm_project__={here}")
    values["search_mapped"] = middle(render("pm_search_mapped", shot("searched.usda"),
                                            extra=(*project_map, "--search-path", "P:/__farm_project__")))
    cache = render.folder / "pm_cache"
    values["cache"] = middle(render("pm_cache", stage, extra=(*project_map, "--path-map", f"P:/__farm_cache__={cache.as_posix()}",
                                                              "--texture-cache", "auto", "--texture-cache-path", "P:/__farm_cache__")))
    assert any(cache.rglob("*.tx")), "the .tx files where the cache folder is mapped to"
    equals = render.folder / "pm=project"
    equals.mkdir(exist_ok=True)
    for name in ("plane.usda", "pm_grey.png"):
        (equals / name).write_bytes((project / name).read_bytes())
    stage = shot("P:/__farm=project__/plane.usda")
    values["equals"] = middle(render("pm_equals", stage, extra=("--path-map", f"P:/__farm=project__={equals.as_posix()}")))
    map_file.write_text(json.dumps({"P:/__farm=project__": equals.as_posix()}))
    values["equals_file"] = middle(render("pm_equals_file", stage, extra=("--path-map-file", str(map_file))))
    for name, value in values.items():
        assert abs(value - 0.5) < 0.03, (name, value)  # raw 128 through the mapped asset's own texture


def test_self_test(render):
    """USD Nodes plan 38 › F: --self-test checks the install (plugins, shader registry, path-map resolver, colour
    management) and renders its built-in stage on every device of the machine — UsdPreviewSurface and MaterialX, 0.5
    each — with a SELF_TEST line per check and exit 0."""
    result = subprocess.run([render.path, "--self-test"], capture_output=True, text=True, timeout=900, check=False)
    lines = [line for line in result.stdout.splitlines() if line.startswith("SELF_TEST")]
    assert result.returncode == 0 and lines[-1] == "SELF_TEST OK", result.stdout[-3000:]
    checks = {line.split()[1]: line.split()[2] for line in lines[:-1]}
    for check in ("resources", "usd-plugins", "shader-registry", "path-map", "colour-management", "render:CPU"):
        assert checks.get(check) == "OK", (check, lines)


def test_cycles_usd_render_for_a_farm(render):
    """What a farm manager relies on (USD Nodes plan 37 › A4, C4, C5, C12; plan 38 › C): a frame above 2048² is
    written (tiling lost it); products keep their passes beside a PNG image; a product that can have nothing fails
    instead of exiting 0 over no file; husk's and Houdini's frame tokens, sub-frames in files of their own; fixed exit
    codes (2 usage, 3 an unreadable stage); ALF_PROGRESS lines; SIGTERM ends with 130 and no image."""
    import OpenImageIO as oiio

    folder = render.folder.as_posix()

    def run(stage: str, *extra, name="farm", frames="2", resolution="48x32", samples="2"):
        usd = render.folder / f"{name}.usda"
        usd.write_text(stage)
        command = [render.path, str(usd), *extra, "--frames", frames, "--resolution", resolution, "--samples",
                   samples, "--camera", "/world/cam", "--device", render.device]
        return subprocess.run(command, capture_output=True, text=True, timeout=900, check=False)

    big = run(id_stage(), str(render.folder / "farm_4k.####.exr"), resolution="4096x1040", samples="1")
    assert big.returncode == 0 and (render.folder / "farm_4k.0002.exr").is_file(), big.stdout[-1500:]
    assert "ALF_PROGRESS 100%" in big.stdout, big.stdout[-1500:]

    tokens = {"tok_a.${F4}.exr": ["color", "primId"], "tok_b.%d.exr": ["color"], "tok_c.$FF.exr": ["color"],
              "tok_d.$F99999999999999999999.exr": ["color"]}
    result = run(products_stage(folder, tokens), str(render.folder / "farm_beauty.####.png"), "--products",
                 name="tokens", frames="2,2.5")
    written = sorted(p.name for p in render.folder.iterdir() if p.name.startswith("tok_"))
    assert result.returncode == 0, result.stdout[-1500:]
    assert written == ["tok_a.0002.5.exr", "tok_a.0002.exr", "tok_b.2.5.exr", "tok_b.2.exr", "tok_c.2.5.exr",
                       "tok_c.2.exr", f"tok_d.{2:016d}.5.exr", f"tok_d.{2:016d}.exr"], written
    names = list(oiio.ImageBuf(str(render.folder / "tok_a.0002.exr")).spec().channelnames)
    assert any("Prim ID" in n for n in names), ("the product keeps its pass beside a PNG image", names)
    assert (render.folder / "farm_beauty.0002.png").is_file()

    empty = run(products_stage(folder, {"none.$F4.exr": ["alpha"]}), "--products", name="empty")
    assert empty.returncode == 2 and "has no pass" in empty.stdout, (empty.returncode, empty.stdout[-800:])
    assert not (render.folder / "none.0002.exr").exists()
    missing = subprocess.run([render.path, str(render.folder / "no_such.usda"), str(render.folder / "x.exr")],
                             capture_output=True, text=True, timeout=120, check=False)
    assert missing.returncode == 3, (missing.returncode, missing.stdout[-500:])
    assert subprocess.run([render.path], capture_output=True, text=True, timeout=120).returncode == 2

    if sys.platform != "win32":  # Windows has no SIGTERM to send (terminate() kills)
        usd = render.folder / "interrupt.usda"
        usd.write_text(id_stage())
        image = render.folder / "interrupt.0001.exr"
        process = subprocess.Popen([render.path, str(usd), str(render.folder / "interrupt.####.exr"), "--frames", "1",
                                    "--resolution", "512x512", "--samples", "100000", "--camera", "/world/cam",
                                    "--device", render.device], stdout=subprocess.PIPE, text=True)
        for line in process.stdout:
            if line.startswith("ALF_PROGRESS"):
                break
        process.send_signal(signal.SIGTERM)
        out, _ = process.communicate(timeout=120)
        assert process.returncode == 130 and "interrupted" in out, (process.returncode, out[-800:])
        assert not image.exists() and not list(render.folder.glob(".interrupt*partial*"))


def subset_instance_stage(arrays: bool) -> str:
    """Three instances of a prototype of two faces in a row, seen from above under the white dome: the left face bound
    through a GeomSubset to a matte whose diffuse colour is the per-instance primvar "tint", the right face through
    another subset to a matte of another per-instance primvar, "shade". ``arrays``: cycles:instance_arrays."""
    def matte(name: str, primvar: str) -> str:
        return f"""    def Material "{name}"
    {{
        token outputs:surface.connect = </world/{name}/surface.outputs:surface>
        def Shader "surface"
        {{
            uniform token info:id = "UsdPreviewSurface"
            color3f inputs:diffuseColor.connect = </world/{name}/tint.outputs:result>
            float inputs:roughness = 1
            int inputs:useSpecularWorkflow = 1
            color3f inputs:specularColor = (0, 0, 0)
            token outputs:surface
        }}
        def Shader "tint"
        {{
            uniform token info:id = "UsdPrimvarReader_float3"
            token inputs:varname = "{primvar}"
            float3 inputs:fallback = (1, 1, 1)
            float3 outputs:result
        }}
    }}
"""
    def subset(name: str, face: int, material: str) -> str:
        return f"""                def GeomSubset "{name}" (prepend apiSchemas = ["MaterialBindingAPI"])
                {{
                    uniform token elementType = "face"
                    uniform token familyName = "materialBind"
                    int[] indices = [{face}]
                    rel material:binding = </world/{material}>
                }}
"""
    return (HEADER % 1).replace("    metersPerUnit = 1\n", '    metersPerUnit = 1\n    renderSettingsPrimPath = '
                                '"/Render/settings"\n', 1) + f'''def Xform "world"
{{
    def PointInstancer "row"
    {{
        rel prototypes = </world/row/protos/pair>
        int[] protoIndices = [0, 0, 0]
        point3f[] positions = [(-4, 0, 0), (0, 0, 0), (4, 0, 0)]
        color3f[] primvars:tint = [(0.8, 0.1, 0.1), (0.1, 0.8, 0.1), (0.1, 0.1, 0.8)] (interpolation = "vertex")
        color3f[] primvars:shade = [(0.2, 0.2, 0.6), (0.6, 0.2, 0.2), (0.2, 0.6, 0.2)] (interpolation = "vertex")
        def Scope "protos"
        {{
            def Mesh "pair"
            {{
                int[] faceVertexCounts = [4, 4]
                int[] faceVertexIndices = [0, 1, 4, 3, 1, 2, 5, 4]
                point3f[] points = [(-1.5, -1.5, 0), (0, -1.5, 0), (1.5, -1.5, 0), (-1.5, 1.5, 0), (0, 1.5, 0), (1.5, 1.5, 0)]
                normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1), (0, 0, 1)] (interpolation = "vertex")
                uniform token subdivisionScheme = "none"
                uniform token subsetFamily:materialBind:familyType = "partition"
{subset("left", 0, "full")}{subset("right", 1, "half")}            }}
        }}
    }}
{matte("full", "tint")}{matte("half", "shade")}    def DomeLight "sky"
    {{
        float inputs:intensity = 1
    }}
    def Camera "cam"
    {{
        float focalLength = 35
        float horizontalAperture = 36
        float verticalAperture = 36
        double3 xformOp:translate = (0, 0, 14)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }}
}}
def Scope "Render"
{{
    def RenderSettings "settings"
    {{
        rel camera = </world/cam>
        custom bool cycles:instance_arrays = {1 if arrays else 0}
    }}
}}
'''


def test_instance_primvars_through_material_subsets(render):
    """USD Nodes plan 37 › D11: which instance primvars a prototype's shaders read was chosen before the shaders of its
    material subsets were known: a shader bound through a GeomSubset read every instance primvar as 0 (black faces
    here). Each face shows its instance's primvar (the left "tint", the right "shade"), placed by Cycles or as
    objects."""
    size = 96
    tints = ((0.8, 0.1, 0.1), (0.1, 0.8, 0.1), (0.1, 0.1, 0.8))
    shades = ((0.2, 0.2, 0.6), (0.6, 0.2, 0.2), (0.2, 0.6, 0.2))
    for arrays in (False, True):
        pixels = render(f"subset_primvars_{'arrays' if arrays else 'objects'}", subset_instance_stage(arrays),
                        size=(size, size), samples=16)
        wrong = {}
        for i, x in enumerate((-4, 0, 4)):
            for dx, expected in ((-0.75, tints[i]), (0.75, shades[i])):
                column = round(((x + dx) / 7.2 + 1) * size / 2)
                got = pixels[size // 2 - 2: size // 2 + 2, column - 2: column + 2].mean(axis=(0, 1))
                if max(abs(float(g) - e) for g, e in zip(got, expected)) > 0.03:
                    wrong[f"instance {i} {'left' if dx < 0 else 'right'}"] = ([round(float(g), 3) for g in got],
                                                                             expected)
        assert not wrong, f"arrays={arrays} (got, expected): {wrong}"


def test_materialx_deep_chain(render):
    """USD Nodes plan 37 › D12: the MaterialX translator recurses once per node of a chain with large frames; eight
    chained mixes overflowed a Windows thread's 1 MB stack and killed the render. 200 chained mixes (each passing its
    foreground on) render their first value."""
    depth = 200
    shaders = mtlx_node("m0", "ND_constant_color3", "color3f inputs:value = (0.42, 0.42, 0.42)", "color3")
    for i in range(1, depth + 1):
        shaders += mtlx_node(f"m{i}", "ND_mix_color3", f"color3f inputs:fg.connect = </world/mat/m{i - 1}.outputs:out>\n"
                             "            color3f inputs:bg = (0, 0, 0)\n            float inputs:mix = 1", "color3")
    value = float(render("mtlx_deep_chain", plane(unlit(shaders, f"/world/mat/m{depth}.outputs:out", "color3")))
                  [16:32, 16:32, 0].mean())
    assert abs(value - 0.42) < 0.01, value


TESTS = [test_dome_radiance, test_texture_colour_spaces, test_materialx, test_materialx_relative_image_keeps_its_colour_space,
         test_materialx_shader_named_as_material,
         test_materialx_bump, test_materialx_values, test_materialx_matrices, test_materialx_edfs_and_artistic_ior,
         test_materialx_layering_conserves_energy, test_materialx_sheen_is_conty_kulla,
         test_materialx_surface_over_interior, test_materialx_noise_is_materialx_noise,
         test_materialx_anisotropy_follows_uv, test_osl_shading_system, test_shader_registry,
         test_light_and_shadow_links, test_implicit_cube_and_stage_units, test_catmull_rom_curve,
         test_preview_shading, test_id_aovs, test_primvars_named_as_passes_and_karma_ray_values,
         test_render_vars_of_one_name, test_instance_arrays, test_motion_vectors_of_moving_parts, test_assets_of_many_meshes, test_assets_between_frames,
         test_instance_arrays_between_frames,
         test_scattered_instanceable_assets_nest, test_small_instance_arrays_are_expanded,
         test_linked_instanceable_assets_nest, test_shader_aovs, test_nested_volumes, test_instance_random_ids,
         test_embedded_stage_renders_as_the_delegate, test_adaptive_subdivision_is_measured_from_the_render_camera,
         test_dicing_camera_and_offscreen_scale, test_frames_of_a_run_are_split_as_alone,
         test_a_mesh_split_again_is_shaded_as_alone,
         test_adaptive_space_object, test_a_split_too_fine_is_an_error,
         test_a_custom_lens_is_split_by_the_projection, test_only_what_changes_the_split_splits_again, test_viewers_do_not_split_again, test_render_products, test_cycles_usd_render_for_a_farm,
         test_path_maps_for_a_mixed_farm, test_self_test,
         test_nested_placements_turned_emissive_between_frames,
         test_many_prototypes_of_a_moving_instancer_between_frames,
         test_nesting_follows_a_shader_turned_emissive_without_the_light_tree,
         test_more_placements_than_cycles_can_index_fail, test_instance_arrays_with_shadow_linking,
         test_instance_arrays_of_curves, test_a_deforming_prototype_under_still_instancers_between_frames,
         test_instance_primvars_through_material_subsets, test_materialx_deep_chain,
         test_instance_arrays_turning_fast, test_default_volume_color_as_a_string,
         test_more_light_link_sets_than_cycles_holds, test_a_deforming_mesh_refits_its_bvh_between_frames]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    parser.add_argument("--renderer", required=True, help="cycles_usd_render")
    parser.add_argument("--device", default="CPU")
    parser.add_argument("--keep", default="", help="a folder for the stages and images (default: a temporary one)")
    parser.add_argument("--lib", default="", help="the precompiled libraries (OpenImageIO's Python module)")
    parser.add_argument("tests", nargs="*")
    args = parser.parse_args()
    os.environ["CYCLES_NESTED_INSTANCES_MIN"] = "1"  # the tests' arrays are small: nested all the same
    platform = {"linux": "linux_x64", "darwin": "macos_arm64", "win32": "windows_x64"}.get(sys.platform, "")
    lib = Path(args.lib) if args.lib else REPO / "lib" / platform
    if sys.platform == "linux" and os.environ.get("HYDRA_TESTS_LIBS") != str(lib):
        # OpenImageIO's module links the precompiled libraries: once more with them on the library path.
        folders = [str(p) for p in sorted(lib.glob("*/lib"))]
        environment = dict(os.environ, HYDRA_TESTS_LIBS=str(lib),
                           LD_LIBRARY_PATH=os.pathsep.join(folders + [os.environ.get("LD_LIBRARY_PATH", "")]))
        os.execve(sys.executable, [sys.executable, *sys.argv], environment)
    with tempfile.TemporaryDirectory() as temporary:
        folder = Path(args.keep or temporary)
        folder.mkdir(parents=True, exist_ok=True)
        render = Renderer(os.path.abspath(args.renderer), args.device, folder, lib)
        failed = []
        for test in TESTS:
            if args.tests and test.__name__ not in args.tests and test.__name__[5:] not in args.tests:
                continue
            try:
                test(render)
                print(f"PASS {test.__name__}", flush=True)
            except AssertionError as error:
                failed.append(test.__name__)
                print(f"FAIL {test.__name__}: {error}", flush=True)
    print(f"{'HYDRA_TESTS OK' if not failed else 'HYDRA_TESTS FAILED: ' + ', '.join(failed)} ({args.device})")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
