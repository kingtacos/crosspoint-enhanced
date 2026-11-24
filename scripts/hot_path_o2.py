"""
Compile hot rendering and EPUB layout libraries with -O2 instead of -Os.
Targets GfxRenderer, EpdFont, and Epub for faster glyph blitting, dithering,
and chapter pagination on the ESP32-C3.
"""

Import("env")

HOT_O2_SEGMENTS = (
    "/GfxRenderer/",
    "/EpdFont/",
    "/Epub/",
    "/AnimatedGIF/",
    "/JpegToBmpConverter/",
    "/PngToBmpConverter/",
    "/BmpToBmpConverter/",
    "/GifToBmpConverter/",
    "/uzlib/",
    "/InflateReader/",
    "/ZipFile/",
    "/SdFat/",
    "/FreeInkUI/",
    "/FreeInkDisplay/",
    "/FreeInkFont/",
    "/expat/",
    "/MiniBidi/",
    "/EpubReaderActivity.cpp",
    "/OpenLibraryActivity.cpp",
    "/HttpDownloader.cpp",
)

HOT_O3_SEGMENTS = (
    "/miniz/",
    "/JPEGDEC/",
    "/PNGdec/",
    "/Arduino-wolfSSL/",
    "/GameBoyActivity.cpp",
)


def boost_hot_paths(env, node):
    path = node.get_abspath().replace("\\", "/")
    target_opt = None
    if any(seg in path for seg in HOT_O3_SEGMENTS):
        target_opt = "-O3"
    elif any(seg in path for seg in HOT_O2_SEGMENTS):
        target_opt = "-O2"
    if target_opt:
        flags = [f for f in env.get("CCFLAGS", []) if f not in ("-Os", "-O2", "-O3")]
        flags.append(target_opt)
        return env.Object(node, CCFLAGS=flags)
    return node


env.AddBuildMiddleware(boost_hot_paths)
