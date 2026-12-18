"""Verify Python backend staging, options, read-only source handling, and clean."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

DRIVER = sys.argv[1]


def write(path, text, executable=False):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    if executable:
        path.chmod(0o755)


def run(root, steps, *, fake=True, fail=False, build_fails=False, extra_env=None):
    """Run the recipe driver and return the recorded process calls."""
    for folder in ("source/app", "build", "install", "ingredients", "bin"):
        (root / folder).mkdir(parents=True, exist_ok=True)
    recipe = root / "recipe.yaml"
    write(
        recipe,
        "name: test\nauthor: Test\nemail: test@test.com\nversion: 1.0.0\n"
        "recipes:\n- name: app\n  steps:\n"
        + steps
        + "packs:\n- name: test\n  summary: Test\n  type: ingredient\n",
    )
    env = dict(
        os.environ,
        CHEF_TEST_LOG=str(root / "calls.jsonl"),
        CHEF_TEST_BUILD_FAIL=str(int(build_fails)),
    )
    env.update(extra_env or {})
    if fake:
        recorder = (
            f"#!{sys.executable}\n"
            + '''import json, os, sys
from pathlib import Path
name = Path(sys.argv[0]).name
with open(os.environ['CHEF_TEST_LOG'], 'a') as out:
    out.write(json.dumps({
        'tool': name,
        'args': sys.argv[1:],
        'cwd': os.getcwd(),
        'pip_break': os.environ.get('PIP_BREAK_SYSTEM_PACKAGES'),
        'pip_no_version': os.environ.get('PIP_DISABLE_PIP_VERSION_CHECK'),
        'no_bytecode': os.environ.get('PYTHONDONTWRITEBYTECODE'),
        'pip_cache': os.environ.get('PIP_CACHE_DIR'),
        'tmpdir': os.environ.get('TMPDIR'),
    }) + '\\n')
if os.environ['CHEF_TEST_BUILD_FAIL'] == '1':
    sys.exit(8)
'''
        )
        write(root / "bin" / "python3", recorder, True)
        env["PATH"] = str(root / "bin") + os.pathsep + env["PATH"]
    result = subprocess.run(
        [
            DRIVER,
            str(recipe),
            str(root),
            str(root / "source"),
            str(root / "build"),
            str(root / "install"),
            str(root / "ingredients"),
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=60,
    )
    diagnostics = result.stdout + result.stderr
    assert (result.returncode != 0) == fail, diagnostics
    log = root / "calls.jsonl"
    if not log.exists():
        return []
    return [json.loads(line) for line in log.read_text().splitlines()]


with tempfile.TemporaryDirectory(prefix="chef-python-backend space-") as directory:
    base = Path(directory)

    # Default flags, staging, environment overrides, and clean.
    root = base / "default"
    write(root / "source/app/pyproject.toml", "[build-system]\nrequires = ['setuptools']\n")
    calls = run(
        root,
        "  - name: build\n"
        "    type: build\n"
        "    system: python\n",
    )
    assert len(calls) == 1, calls
    py = calls[0]
    assert py["tool"] == "python3", py
    assert py["cwd"] == str(root / "build/app"), py
    assert py["args"] == [
        "-m", "pip", "install",
        "--no-build-isolation",
        "--no-deps",
        "--ignore-installed",
        "--root=" + str(root / "install"),
        "--prefix=/usr",
        str(root / "build/app/src"),
    ], py
    assert py["pip_break"] == "1", py
    assert py["pip_no_version"] == "1", py
    assert py["no_bytecode"] == "1", py
    assert py["pip_cache"] == str(root / "build/app/pip-cache"), py
    assert py["tmpdir"] == str(root / "build/app/tmp"), py
    assert (root / "build/app/src/pyproject.toml").exists()

    # Clean removes staged source, cache, and temp dirs without spawning python3.
    clean_calls = run(
        root,
        "  - name: build\n"
        "    type: build\n"
        "    system: python\n",
        extra_env={"CHEF_TEST_CLEAN": "1"},
    )
    assert len(clean_calls) == 1, clean_calls
    assert not (root / "build/app/src").exists()
    assert not (root / "build/app/pip-cache").exists()
    assert not (root / "build/app/tmp").exists()

    # Custom prefix, build isolation override, and source-dir with symlinked read-only source.
    root = base / "readonly"
    ro_source = root / "ro-project/sub"
    write(ro_source / "setup.py", "from setuptools import setup\nsetup()\n")
    (root / "source").mkdir(parents=True, exist_ok=True)
    os.symlink(root / "ro-project", root / "source/app")
    os.chmod(ro_source / "setup.py", 0o444)
    os.chmod(ro_source, 0o555)
    try:
        calls = run(
            root,
            "  - name: build\n"
            "    type: build\n"
            "    system: python\n"
            "    source-dir: sub\n"
            "    arguments: [--prefix=/usr/local, --build-isolation, --no-compile]\n"
            "    env: {PYTHONDONTWRITEBYTECODE: '0'}\n",
        )
        assert len(calls) == 1, calls
        args = calls[0]["args"]
        assert "--no-build-isolation" not in args and "--build-isolation" in args, args
        assert "--prefix=/usr/local" in args and "--prefix=/usr" not in args, args
        assert "--root=" + str(root / "install") in args, args
        assert "--no-compile" in args, args
        assert calls[0]["no_bytecode"] == "0", calls[0]
        assert os.access(root / "build/app/src", os.W_OK)
        assert (root / "build/app/src/setup.py").exists()

        # Verify clean succeeds even after staging from read-only mode bits.
        run(
            root,
            "  - name: build\n"
            "    type: build\n"
            "    system: python\n"
            "    source-dir: sub\n",
            extra_env={"CHEF_TEST_CLEAN": "1"},
        )
        assert not (root / "build/app/src").exists()
    finally:
        os.chmod(ro_source, 0o755)
        os.chmod(ro_source / "setup.py", 0o644)

    # Custom --root is constrained to the staging root.
    root = base / "custom-root"
    calls = run(
        root,
        "  - name: build\n"
        "    type: build\n"
        "    system: python\n"
        "    arguments: [--root=/subroot]\n",
    )
    assert "--root=" + str(root / "install/subroot") in calls[0]["args"], calls[0]["args"]

    # Target mode rewrites --target inside install root and omits --root/--prefix.
    root = base / "target"
    calls = run(
        root,
        "  - name: build\n"
        "    type: build\n"
        "    system: python\n"
        "    arguments: [--target, /pylib]\n",
    )
    args = calls[0]["args"]
    assert "--target" in args and args[args.index("--target") + 1] == str(root / "install/pylib"), args
    assert not any(a.startswith("--root") or a.startswith("--prefix") for a in args), args

    # Windows target platform uses Program Files as default prefix.
    root = base / "windows"
    calls = run(
        root,
        "  - name: build\n"
        "    type: build\n"
        "    system: python\n",
        extra_env={"CHEF_TEST_PLATFORM": "windows"},
    )
    assert "--prefix=Program Files" in calls[0]["args"], calls[0]["args"]

    # Invalid arguments must fail before spawning python3.
    for n, bad_args in enumerate((
        ["--prefix=../escape"],
        ["--root=../escape"],
        ["--target=../escape"],
        ["--target", "/pylib", "--prefix=/usr"],
        ["--prefix"],
    )):
        assert run(
            base / f"invalid-{n}",
            "  - name: build\n"
            "    type: build\n"
            "    system: python\n"
            f"    arguments: {json.dumps(bad_args)}\n",
            fail=True,
        ) == []

    # Build failures propagate non-zero exit status.
    calls = run(
        base / "fail",
        "  - name: build\n"
        "    type: build\n"
        "    system: python\n",
        fail=True,
        build_fails=True,
    )
    assert len(calls) == 1, calls

print("Python backend recorder tests passed")

# Run the real Python scenario only when pip and setuptools are available.
if (
    subprocess.run(
        [sys.executable, "-c", "import pip, setuptools"],
        capture_output=True,
    ).returncode == 0
):
    with tempfile.TemporaryDirectory(prefix="chef-real-python-") as directory:
        root = Path(directory)
        source = root / "source/app"
        write(
            source / "pyproject.toml",
            '[build-system]\nrequires = ["setuptools"]\nbuild-backend = "setuptools.build_meta"\n',
        )
        write(
            source / "setup.cfg",
            "[metadata]\nname = chef-py-sample\nversion = 0.1.0\n\n"
            "[options]\npackages = chef_py_sample\n\n"
            "[options.entry_points]\nconsole_scripts =\n"
            "    chef-py-sample = chef_py_sample:main\n",
        )
        write(
            source / "chef_py_sample/__init__.py",
            'def main():\n    print("python-ok")\n',
        )
        steps = "  - name: build\n    type: build\n    system: python\n"
        run(root, steps, fake=False)
        script = root / "install/usr/bin/chef-py-sample"
        assert script.exists(), list((root / "install").rglob("*"))
        assert (
            subprocess.check_output(
                [sys.executable, str(script)],
                env=dict(
                    os.environ,
                    PYTHONPATH=":".join(
                        str(p)
                        for p in (root / "install").rglob("*packages")
                        if p.is_dir()
                    ),
                ),
                text=True,
            ).strip()
            == "python-ok"
        )
        run(root, steps, fake=False, extra_env={"CHEF_TEST_CLEAN": "1"})
        assert not (root / "build/app/src").exists()
        print("Real Python build/install/clean passed")
else:
    print("SKIP real Python: pip/setuptools not installed")
