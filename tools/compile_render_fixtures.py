"""Compile registered gpu_impl/runtime test shaders to raw DXIL and SPIR-V.

Each entry point becomes shader_bytecode/<source>.<entry>.<dxil|spirv>.bin. The gpu_impl
tests read only these files, so a test process never loads DXC.
"""
import argparse
import os
from pathlib import Path
import subprocess

FIXTURES = (
    ("gpu_impl", "compute", "TransformInput", "cs_6_0"),
    ("gpu_impl", "compute", "ReadConstants", "cs_6_0"),
    ("gpu_impl", "compute", "ReadPushConstants", "cs_6_0"),
    ("gpu_impl", "compute", "SampleImage", "cs_6_0"),
    ("gpu_impl", "compute", "CombineGroups", "cs_6_0"),
    ("gpu_impl", "graphics", "FullscreenVS", "vs_6_0"),
    ("gpu_impl", "graphics", "SolidPS", "ps_6_0"),
    ("gpu_impl", "lines", "LineVS", "vs_6_0"),
    ("gpu_impl", "lines", "LinePS", "ps_6_0"),
    ("gpu_impl", "geometry", "VSMain", "vs_6_0"),
    ("runtime", "texture_upload", "LoadUploadedTexture", "cs_6_0"),
)

TARGETS = (
    ("dxil", ["-Qstrip_rootsignature"]),
    ("spirv", ["-spirv", "-fspv-target-env=vulkan1.2", "-fvk-use-dx-layout"]),
)


def compile_fixtures(root, dxc, output_dir, environment=None):
    output_dir.mkdir(parents=True, exist_ok=True)
    for module, source, entry, profile in FIXTURES:
        data = root / "modules" / module / "tests/data"
        for suffix, options in TARGETS:
            output = output_dir / f"{source}.{entry}.{suffix}.bin"
            result = subprocess.run([str(dxc), "-I", str(root / "shaderlib"), "-E", entry, "-T", profile,
                                     *options, "-Fo", str(output), str(data / f"{source}.hlsl")], env=environment)
            if result.returncode:
                return False
    return True


def main():
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dxc", type=Path, default=root / "SDKs/radray_dxc/extracted/bin" / ("dxc.exe" if os.name == "nt" else "dxc"))
    parser.add_argument("--output-dir", type=Path, default=root / "build/test_shaders/shader_bytecode")
    args = parser.parse_args()
    if not args.dxc.is_file():
        parser.error(f"DXC not found: {args.dxc}; restore the SDK manually or pass --dxc")
    if not compile_fixtures(root, args.dxc.resolve(), args.output_dir.resolve()):
        parser.error("shader compilation failed; see DXC diagnostics above")
    print("Raw GPU fixtures updated. Run tools/compile_test_shaders.py to prepare and verify the complete bundle.")


if __name__ == "__main__":
    main()
