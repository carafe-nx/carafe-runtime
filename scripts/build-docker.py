import csv
import hashlib
import io
import os
from pathlib import Path
import re
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[1]
BUILD_VOLUME = "carafe-runtime-build"
OPTIONS = {
    "CARAFE_ENABLE_LOADER", "CARAFE_ENABLE_CONFIG", "CARAFE_ENABLE_OVERLAY",
    "CARAFE_ENABLE_ORCHESTRATOR", "CARAFE_ENABLE_DXWRAPPER", "CARAFE_ENABLE_MONO",
    "CARAFE_ENABLE_WINE_UNIX",
}
DIRECTORIES = {
    "CARAFE_EXTERNAL_MODULES_DIR": "/input/modules",
    "CARAFE_EXTRA_PATCHES_DIR": "/input/patches",
}


def docker(*args, capture=False):
    result = subprocess.run(
        ["docker", *args], check=True, text=True, stdout=subprocess.PIPE if capture else None,
    )
    return result.stdout.strip() if capture else None


def mount(kind, source, target, read_only=False):
    value = io.StringIO()
    fields = [f"type={kind}", f"source={source}", f"target={target}"]
    if read_only:
        fields.append("readonly")
    csv.writer(value).writerow(fields)
    return ["--mount", value.getvalue().strip()]


def build_options(arguments):
    options = dict.fromkeys(OPTIONS, "OFF")
    paths = dict.fromkeys(DIRECTORIES)
    for argument in arguments:
        match = re.fullmatch(r"-D(CARAFE_[A-Z_]+)(?::(BOOL|PATH))?=(.*)", argument)
        if not match:
            raise ValueError(f"Unknown build argument: {argument}")
        name, kind, value = match.groups()
        if name in options and kind != "PATH":
            value = value.upper()
            if value not in {"ON", "TRUE", "YES", "Y", "1", "OFF", "FALSE", "NO", "N", "0", ""}:
                raise ValueError(f"{name} must be a boolean")
            options[name] = "ON" if value in {"ON", "TRUE", "YES", "Y", "1"} else "OFF"
        elif name in paths and kind != "BOOL":
            path = Path(value).expanduser().resolve() if value else None
            if path and not path.is_dir():
                raise ValueError(f"{name} is not a directory: {path}")
            paths[name] = path
        else:
            raise ValueError(f"Unknown build argument: {argument}")
    return options, paths


def build_image(target):
    tag = f"carafe-runtime-build:{target}"
    docker("build", "--target", target, "-t", tag, str(ROOT / "docker"))
    identity = docker(
        "image", "inspect", "--format",
        "{{.Id}} {{.Os}}/{{.Architecture}} {{json .RootFS.Layers}} {{json .Config.Env}}", tag, capture=True,
    )
    image, content = identity.split(" ", 1)
    return image, hashlib.sha256(content.encode("utf-8")).hexdigest()


def carafe_asset_mounts():
    source = Path(os.environ.get("CARAFE_SOURCE_DIR") or ROOT.parent / "carafe").expanduser().resolve()
    mounts = []
    for relative, target in (
        ("assets/switch", "/input/switch-art"),
        ("runtime/overlay/fonts", "/input/overlay-fonts"),
    ):
        if not (source / relative).is_dir():
            raise ValueError(f"Missing Carafe assets at {source / relative}; set CARAFE_SOURCE_DIR to the Carafe checkout")
        mounts += mount("bind", source / relative, target, True)
    return mounts


def main(arguments):
    if arguments in (["-h"], ["--help"]):
        print("Usage: build-docker [-DCARAFE_ENABLE_<feature>=ON|OFF] "
              "[-DCARAFE_EXTERNAL_MODULES_DIR=<directory>] [-DCARAFE_EXTRA_PATCHES_DIR=<directory>]")
        return
    options, paths = build_options(arguments)
    asset_mounts = carafe_asset_mounts()
    jobs = os.environ.get("JOBS", str(os.cpu_count() or 4))
    if not re.fullmatch(r"[1-9][0-9]*", jobs):
        raise ValueError("JOBS must be a positive integer")
    workspace = hashlib.sha256(os.fsencode(os.path.normcase(ROOT))).hexdigest()
    output = ROOT / "out"
    output.mkdir(exist_ok=True)
    docker_arguments = [
        "run", "--rm", "--entrypoint", "bash",
        *mount("volume", BUILD_VOLUME, "/build"),
        *mount("bind", ROOT, "/source", True),
        *mount("bind", output, "/output"),
        "--env", f"JOBS={jobs}",
    ]
    if hasattr(os, "getuid"):
        docker_arguments += ["--env", f"CARAFE_OUTPUT_OWNER={os.getuid()}:{os.getgid()}"]
    for name, path in paths.items():
        if path:
            docker_arguments += mount("bind", path, DIRECTORIES[name], True)
    docker_id, runtime_cache_key = build_image("runtime")
    environment = [argument for name, value in sorted(options.items()) for argument in ("--env", f"{name}={value}")]
    dxwrapper_cache_key = ""
    if options["CARAFE_ENABLE_DXWRAPPER"] == "ON":
        dxwrapper_id, dxwrapper_cache_key = build_image("dxwrapper")
        docker(
            *docker_arguments, *environment, dxwrapper_id, "/source/scripts/build-in-container.sh",
            "dxwrapper", workspace, dxwrapper_cache_key,
        )
    docker(
        *docker_arguments, *asset_mounts, *environment, docker_id, "/source/scripts/build-in-container.sh",
        "runtime", workspace, runtime_cache_key, dxwrapper_cache_key,
    )


if __name__ == "__main__":
    try:
        main(sys.argv[1:])
    except subprocess.CalledProcessError as error:
        sys.exit(f"Carafe Docker build: docker {error.cmd[1]} exited with status {error.returncode}")
    except (OSError, ValueError) as error:
        sys.exit(f"Carafe Docker build: {error}")
