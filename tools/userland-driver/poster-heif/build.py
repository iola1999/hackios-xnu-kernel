"""Build the K90 photo wallpaper helper and its crop/alpha regression test."""
import argparse
from pathlib import Path
import subprocess


SOURCES = {
    "kvazaar": ("https://github.com/ultravideo/kvazaar.git", "6040962bed5cc68c5ad01234c38c08b8b2822068"),
    "libheif": ("https://github.com/strukturag/libheif.git", "35dad50a9145332a7bfdf1ff6aef6801fb613d68"),
}
SOURCE_DIR = Path(__file__).resolve().parent


def run(*cmd):
    subprocess.run(cmd, check=True)


def build_dependencies(work, sdk, arch, target):
    prefix = work / ("install-" + target)
    sdkroot = subprocess.check_output(["xcrun", "--sdk", sdk, "--show-sdk-path"], text=True).strip()
    common = ["-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_POSITION_INDEPENDENT_CODE=ON",
              "-DCMAKE_POLICY_VERSION_MINIMUM=3.5", "-DBUILD_SHARED_LIBS=OFF",
              f"-DCMAKE_INSTALL_PREFIX={prefix}", f"-DCMAKE_OSX_SYSROOT={sdkroot}",
              f"-DCMAKE_OSX_ARCHITECTURES={arch}"]
    if target == "ios":
        common += ["-DCMAKE_SYSTEM_NAME=iOS", "-DCMAKE_SYSTEM_PROCESSOR=arm64",
                   "-DCMAKE_OSX_DEPLOYMENT_TARGET=26.0", "-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY"]
    for name, (url, revision) in SOURCES.items():
        source = work / name
        if not source.exists():
            run("git", "clone", "--no-checkout", url, source)
            run("git", "-C", source, "checkout", "--detach", revision)
        head = subprocess.check_output(["git", "-C", source, "rev-parse", "HEAD"], text=True).strip()
        if head != revision:
            raise ValueError(f"{source} must be at {revision}")
        if name == "kvazaar":
            options = ["-DBUILD_TESTS=OFF", "-DBUILD_KVAZAAR_BINARY=OFF", "-DGIT_SUBMODULE=OFF", "-DUSE_CRYPTO=OFF"]
        else:
            codecs = ("LIBDE265", "X265", "AOM_DECODER", "AOM_ENCODER", "OpenH264_DECODER",
                      "DAV1D", "JPEG_DECODER", "JPEG_ENCODER", "OpenJPEG_DECODER",
                      "OpenJPEG_ENCODER", "FFMPEG_DECODER")
            options = ["-DWITH_KVAZAAR=ON", "-DWITH_KVAZAAR_PLUGIN=OFF", "-DWITH_EXAMPLES=OFF",
                       "-DWITH_GDK_PIXBUF=OFF", "-DWITH_HEADER_COMPRESSION=OFF", "-DBUILD_TESTING=OFF",
                       "-DENABLE_PLUGIN_LOADING=OFF", "-DWITH_LIBSHARPYUV=OFF",
                       "-DCMAKE_DISABLE_FIND_PACKAGE_libsharpyuv=TRUE",
                       f"-DKVAZAAR_INCLUDE_DIR={prefix}/include", f"-DKVAZAAR_LIBRARY={prefix}/lib/libkvazaar.a",
                       *[f"-DWITH_{codec}=OFF" for codec in codecs]]
        build = work / f"{name}-build-{'iphone' if target == 'ios' else target}"
        run("cmake", "-S", source, "-B", build, *common, *options)
        run("cmake", "--build", build, "--parallel", "6")
        run("cmake", "--install", build)
    return prefix


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("work", type=Path, help="Build and dependency directory")
    parser.add_argument("--target", choices=["ios", "mac"], default="ios")
    args = parser.parse_args()
    work = args.work.resolve()
    work.mkdir(exist_ok=True, parents=True)
    ios = args.target == "ios"
    sdk, arch = ("iphoneos", "arm64e") if ios else ("macosx", "arm64")
    prefix = build_dependencies(work, sdk, arch, args.target)
    clang = ["xcrun", "--sdk", sdk, "clang", "-arch", arch, "-fobjc-arc", "-O2", "-Wall", "-Werror",
             "-Wno-deprecated-declarations", f"-I{prefix}/include"]
    if ios:
        clang.append("-miphoneos-version-min=26.0")
    objects = [SOURCE_DIR / "PosterBackground.m", SOURCE_DIR / "PosterHEIF.m",
               prefix / "lib/libheif.a", prefix / "lib/libkvazaar.a", "-Wl,-dead_strip", "-lc++"]
    for name in ("Foundation", "CoreGraphics", "CoreVideo", "VideoToolbox", "ImageIO"):
        objects += ["-framework", name]
    products = work / ("products-" + args.target)
    products.mkdir(exist_ok=True)
    library = products / "libposterheif.dylib"
    test = products / "test-background"
    run(*clang, "-dynamiclib", "-install_name", "/annibale/lib/libposterheif.dylib", *objects, "-o", library)
    run(*clang, SOURCE_DIR / "test-background.m", *objects, "-o", test)
    if ios:
        for binary in (library, test):
            run("codesign", "-f", "-s", "-", binary)
            run("codesign", "--verify", "--strict", binary)
    else:
        run(test)


if __name__ == "__main__":
    main()
