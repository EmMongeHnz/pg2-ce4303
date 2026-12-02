"""Command line of the C worker."""

import subprocess
import time

from worker_native import MIB, WorkerProgram

LONG_ENOUGH_TO_PRINT_S = 1.0


def StartupLine(*arguments: str, config) -> str:
    process = subprocess.Popen([str(WorkerProgram()), "--config", str(config), "--name", "worker-b", *arguments], stdout=subprocess.PIPE, text=True)
    try:
        return process.stdout.readline()
    finally:
        time.sleep(0.05)
        process.terminate()
        process.wait(5)


def test_the_grid_limit_comes_from_the_command_line(tmp_path, pki):
    from test_secure_link import MakeConfig

    config = tmp_path / "config.toml"
    config.write_text(MakeConfig(pki, 1, None).ToToml())
    assert "grid limit 12 MiB" in StartupLine("--max-grid-mib", "12", config=config)
    assert MIB == 1024**2


def test_without_a_limit_the_worker_uses_a_share_of_the_available_memory(tmp_path, pki):
    from test_secure_link import MakeConfig

    config = tmp_path / "config.toml"
    config.write_text(MakeConfig(pki, 1, None).ToToml())
    line = StartupLine(config=config)
    available = next(int(row.split()[1]) for row in open("/proc/meminfo") if row.startswith("MemAvailable:"))
    shown = int(line.split("grid limit ")[1].split(" MiB")[0])
    assert 0.2 * available / 1024 < shown < 0.5 * available / 1024


def test_a_name_is_required(tmp_path):
    result = subprocess.run([str(WorkerProgram())], capture_output=True, text=True)
    assert result.returncode == 2 and "usage" in result.stderr
