"""Read and write .uwu images. See the functions of uwu_codec.codec_cpp: encode, decode, info, frames, pack_jpeg, ...

    import uwu_codec.pillow_plugin      # then PIL.Image.open("a.uwu") and im.save("b.uwu") work
"""
import os
import platform
import sys


def _pick_library():
    """Linux wheels for x86-64 have a second, faster library for CPUs with AVX2 (since about 2013)."""
    fast = os.path.join(os.path.dirname(os.path.abspath(__file__)), "cpp", "codec_native_avx2.so")
    if not sys.platform.startswith("linux") or platform.machine() != "x86_64" or not os.path.isfile(fast):
        return None
    try:
        with open("/proc/cpuinfo", encoding="ascii", errors="replace") as fh:
            flags = next((line for line in fh if line.startswith("flags")), "").split()
    except OSError:
        return None
    return fast if {"avx2", "fma", "bmi1", "bmi2", "f16c", "movbe", "abm"} <= set(flags) else None


_fast = None if os.environ.get("CODEC_NATIVE_LIB") else _pick_library()
if _fast:
    os.environ["CODEC_NATIVE_LIB"] = _fast
try:
    from .codec_cpp import (  # noqa: F401
        NeedMoreData, decode, decode_preview, decode_region, encode, encode_animation, frames, get_chunk, info,
        jpeg_metadata, pack_jpeg, unpack_jpeg, version)
finally:
    if _fast:
        del os.environ["CODEC_NATIVE_LIB"]
