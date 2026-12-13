"""Build the ESP Insights upload ZIP alongside the PlatformIO firmware."""

Import("env")

import os
import shutil
import subprocess


def generate_insights_package(source, target, env):
    build_dir = env.subst("$BUILD_DIR")

    firmware = os.path.join(build_dir, "firmware.bin")
    elf = os.path.join(build_dir, "firmware.elf")
    map_file = os.path.join(build_dir, "firmware.map")
    bootloader = os.path.join(build_dir, "bootloader.bin")
    partitions_bin = os.path.join(build_dir, "partitions.bin")
    partitions_csv = env.subst("$PARTITIONS_TABLE_CSV")

    required = [
        firmware,
        elf,
        map_file,
        bootloader,
        partitions_bin,
        partitions_csv,
    ]

    missing = [p for p in required if not os.path.isfile(p)]

    if missing:
        raise RuntimeError(
            "ESP Insights package is missing build artifacts:\n" + "\n".join(missing)
        )

    # Espressif's Arduino generator expects these names.
    generated_bootloader = os.path.join(build_dir, "firmware.bootloader.bin")
    generated_partitions = os.path.join(build_dir, "firmware.partitions.bin")
    generated_csv = os.path.join(build_dir, "partitions.csv")

    shutil.copy2(bootloader, generated_bootloader)
    shutil.copy2(partitions_bin, generated_partitions)
    shutil.copy2(partitions_csv, generated_csv)

    # Resolve the framework selected by PlatformIO instead of pinning a package
    # cache directory. PlatformIO may install it either under the plain package
    # name or a source-revision-suffixed name, and that is an implementation
    # detail which changes independently of this project.
    framework_dir = env.PioPlatform().get_package_dir(
        "framework-arduinoespressif32"
    )
    generator = (
        os.path.join(framework_dir, "tools", "gen_insights_package.py")
        if framework_dir
        else ""
    )

    if not os.path.isfile(generator):
        raise RuntimeError(
            "ESP Insights generator not found:\n" + generator
        )

    print("")
    print("Generating ESP Insights firmware package...")

    subprocess.check_call([
        env.subst("$PYTHONEXE"),
        generator,
        build_dir,
        "firmware",
        build_dir,
    ])

    print("")
    print("ESP Insights package created:")
    print(os.path.join(build_dir, "firmware.zip"))


# Declare the ZIP as a build artifact so it is also recreated when deleted from
# an otherwise up-to-date build. The map file is produced when linking the ELF.
insights_package = env.Command(
    "$BUILD_DIR/firmware.zip",
    [
        "$BUILD_DIR/firmware.bin",
        "$BUILD_DIR/firmware.elf",
        "$BUILD_DIR/bootloader.bin",
        "$BUILD_DIR/partitions.bin",
        "$PARTITIONS_TABLE_CSV",
        "$PROJECT_DIR/generate_insights.py",
    ],
    generate_insights_package,
)

# Normal builds and uploads must finish packaging the same artifacts they use.
env.Depends("buildprog", insights_package)
env.Depends("upload", insights_package)

# Keep the release script's standalone target, with real build dependencies so
# `pio run -t insights` works from a clean checkout as well.
insights_target = env.Alias("insights", insights_package)
AlwaysBuild(insights_target)
