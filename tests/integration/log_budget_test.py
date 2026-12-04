from pathlib import Path
import subprocess
import tempfile


MIB = 1024 * 1024
COMBINED_LIMIT = 512 * MIB
SINK_LIMIT = COMBINED_LIMIT // 2
URGENT_LIMIT = SINK_LIMIT - 64 * 1024
NORMAL_LIMIT = URGENT_LIMIT - 256 * 1024
BUDGET_MARKER = b"[LOG] the log reached its 256 MiB budget; only terminal lines follow\n"
TERMINAL_RECORDS = b"[EXIT] final exit\n[LIFECYCLE] final status\n[LIFECYCLE] verdict ok\n"


def verify_sink(path):
    size = path.stat().st_size
    expected_size = URGENT_LIMIT + len(TERMINAL_RECORDS)
    if size != expected_size or size > SINK_LIMIT:
        raise RuntimeError(f"{path.name}: expected {expected_size} bytes, got {size}")
    with path.open("rb") as stream:
        stream.seek(NORMAL_LIMIT)
        if stream.read(len(BUDGET_MARKER)) != BUDGET_MARKER:
            raise RuntimeError(f"{path.name}: missing budget marker at the normal limit")
        if stream.read(len(b"[EXC]")) != b"[EXC]":
            raise RuntimeError(f"{path.name}: urgent reserve is missing or the budget marker was repeated")
        stream.seek(URGENT_LIMIT)
        if stream.read() != TERMINAL_RECORDS:
            raise RuntimeError(f"{path.name}: terminal records were dropped, changed or repeated")
    return size


def main():
    source = Path(__file__).resolve().parent
    with tempfile.TemporaryDirectory(prefix="carafe-log-budget-") as directory:
        work = Path(directory)
        build = work / "build"
        binary_directory = work / "bin"
        subprocess.run(
            ["cmake", "-S", str(source), "-B", str(build), "-DCMAKE_BUILD_TYPE=Release",
             f"-DCMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE={binary_directory}"],
            check=True,
        )
        subprocess.run(["cmake", "--build", str(build), "--config", "Release", "--target", "log_budget_test"],
                       check=True)
        binary = binary_directory / "log_budget_test"
        if not binary.is_file():
            binary = binary.with_suffix(".exe")
        subprocess.run([str(binary)], cwd=work, check=True)
        combined_size = sum(verify_sink(work / name) for name in ("autorun_runtime.log", "game.log"))
        if combined_size > COMBINED_LIMIT:
            raise RuntimeError(f"combined log budget exceeded: {combined_size} bytes")
        print(f"log budget: {combined_size:,} bytes across both logs, within 512 MiB")


if __name__ == "__main__":
    main()
