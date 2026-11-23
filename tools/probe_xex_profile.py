"""Run an isolated map-free ReXGlue 0.10.0 analysis of an identified input.

This is a diagnostic probe, not approval to reuse an upstream version profile.
It never invokes the generated program, copies game data, or enables direct dispatch.
"""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import time

OWNER_INPUT_SHA256 = '7da90ffd5f2097c590d8bdd43530605c280259f22bc968aeacd72f812821ccb0'
REQUIRED_VERSION = '0.10.0'


def manifest_text(xex):
    return ('[project]\nname = "tw2_probe"\nsdk_version = "0.10.0"\n'
            f'game_root = {json.dumps(str(xex.parent))}\n\n'
            '[entrypoint]\nout_directory_path = "generated"\n'
            f'file_path = {json.dumps(str(xex))}\n')


def run_probe(rexglue, xex, output, timeout):
    rexglue, xex, output = rexglue.resolve(), xex.resolve(), output.resolve()
    if timeout < 1:
        raise ValueError('Timeout must be positive')
    with xex.open('rb') as source:
        digest = hashlib.sha256(source.read()).hexdigest()
    if digest != OWNER_INPUT_SHA256:
        raise ValueError('Input digest does not match the identified owner input')
    version = subprocess.check_output([str(rexglue), '--version'], text=True, timeout=15).strip()
    if version != REQUIRED_VERSION:
        raise ValueError(f'Requires ReXGlue {REQUIRED_VERSION}, found {version}')
    output.mkdir(parents=True, exist_ok=False)
    (output/'tw2_probe.toml').write_text(manifest_text(xex))
    started = time.monotonic()
    # No foreign functions.toml, hash substitutions or game patches are included.
    command = [str(rexglue), '--log_level', 'off', 'codegen', 'tw2_probe.toml']
    returncode, timed_out = None, False
    with (output/'analysis.log').open('w') as log:
        try:
            result = subprocess.run(command, cwd=output, stdout=log,
                                    stderr=subprocess.STDOUT, timeout=timeout)
            returncode = result.returncode
        except subprocess.TimeoutExpired:
            timed_out = True
    generated = output/'generated'
    cpp = list(generated.rglob('*.cpp')) if generated.exists() else []
    summary = {
        'input_sha256': digest, 'rexglue_version': version,
        'elapsed_seconds': round(time.monotonic()-started, 2),
        'timeout_seconds': timeout, 'timed_out': timed_out,
        'returncode': returncode, 'generated_cpp_count': len(cpp),
        'codegen_completed': returncode == 0 and bool(cpp),
        'game_executed': False, 'runtime_profile_validated': False,
        'note': 'Generated code still needs unresolved-target audit, matching runtime build and device validation.'
    }
    (output/'summary.json').write_text(json.dumps(summary, indent=2)+'\n')
    return summary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--rexglue', type=Path, required=True)
    parser.add_argument('--xex', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True, help='New private output directory')
    parser.add_argument('--timeout', type=int, default=1800)
    args = parser.parse_args()
    try:
        result = run_probe(args.rexglue, args.xex, args.output, args.timeout)
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        parser.exit(1, str(exc)+'\n')
    print(json.dumps(result, indent=2))
    return 0 if result['codegen_completed'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
