"""
Compile hot rendering and EPUB layout libraries with -O2 instead of -Os.
Targets GfxRenderer, EpdFont, and Epub for faster glyph blitting, dithering,
and chapter pagination on the ESP32-C3.
"""

Import("env")

HOT_SEGMENTS = (
    "/GfxRenderer/",
    "/EpdFont/",
    "/Epub/",
    "/JPEGDEC/",
    "/PNGdec/",
    "/AnimatedGIF/",
    "/JpegToBmpConverter/",
    "/PngToBmpConverter/",
    "/BmpToBmpConverter/",
    "/GifToBmpConverter/",
)


def boost_hot_paths(env, node):
    path = node.get_abspath().replace("\\", "/")
    if any(seg in path for seg in HOT_SEGMENTS):
        flags = list(env.get("CCFLAGS", []))
        flags = [f for f in flags if f != "-Os"]
        if "-O2" not in flags:
            flags.append("-O2")
        return env.Object(node, CCFLAGS=flags)
    return node


env.AddBuildMiddleware(boost_hot_paths)
