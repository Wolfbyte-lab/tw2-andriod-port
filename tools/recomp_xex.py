import glob
import hashlib
import os
import re
import resource
import shutil
import stat
import struct
import subprocess
import sys
import time


def find_rexglue_binary():
    candidates = [
        "upstream/rexglue-sdk/out/linux-amd64/rexglue",
        "tools/rexglue-host-build/out/linux-amd64/rexglue",
    ]
    for path in candidates:
        if os.path.isfile(path):
            os.chmod(path, os.stat(path).st_mode | stat.S_IEXEC)
            return os.path.abspath(path)

    for root_dir in ("upstream/rexglue-sdk", "tools/rexglue-host-build"):
        for root, dirs, files in os.walk(root_dir):
            dirs[:] = [d for d in dirs if d not in (".git", "thirdparty")]
            if "rexglue" in files:
                full = os.path.join(root, "rexglue")
                os.chmod(full, os.stat(full).st_mode | stat.S_IEXEC)
                return os.path.abspath(full)
    return ""


def aes_cbc_decrypt(key_bytes, iv_bytes, ciphertext):
    res = subprocess.run(
        [
            "openssl", "enc", "-d", "-aes-128-cbc", "-nopad",
            "-K", key_bytes.hex(),
            "-iv", iv_bytes.hex(),
        ],
        input=ciphertext,
        capture_output=True,
    )
    return res.stdout if res.returncode == 0 else ciphertext


def extract_pdata_functions_from_xex(xex_bytes):
    if len(xex_bytes) < 0x100 or xex_bytes[:4] != b"XEX2":
        return []

    pe_offset = struct.unpack(">I", xex_bytes[8:12])[0]
    sec_offset = struct.unpack(">I", xex_bytes[16:20])[0]
    hdr_count = struct.unpack(">I", xex_bytes[20:24])[0]

    image_base = 0x82000000
    image_size = 0x02000000
    enc_type = 0
    comp_type = 0
    fmt_offset = 0

    if sec_offset + 8 <= len(xex_bytes):
        image_size = struct.unpack(">I", xex_bytes[sec_offset + 4:sec_offset + 8])[0]

    cursor = 24
    for _ in range(hdr_count):
        if cursor + 8 > len(xex_bytes):
            break
        key, val = struct.unpack(">II", xex_bytes[cursor:cursor + 8])
        cursor += 8
        if key == 0x00010201:
            image_base = val
        elif key == 0x000003FF and val + 8 <= len(xex_bytes):
            fmt_offset = val
            enc_type, comp_type = struct.unpack(">HH", xex_bytes[val + 4:val + 8])

    retail_key = bytes.fromhex("20B185A59D28FDC340583FBB0896BF91")
    session_key = b"\x00" * 16
    if enc_type == 1 and sec_offset + 0x160 <= len(xex_bytes):
        session_key = aes_cbc_decrypt(retail_key, b"\x00" * 16, xex_bytes[sec_offset + 0x150:sec_offset + 0x160])

    pe_image = bytearray()
    if comp_type == 1 and fmt_offset + 8 <= len(xex_bytes) and pe_offset < len(xex_bytes):
        fmt_size = struct.unpack(">I", xex_bytes[fmt_offset:fmt_offset + 4])[0]
        blk_cur = fmt_offset + 8
        blk_end = min(len(xex_bytes), fmt_offset + fmt_size)
        src_cur = pe_offset
        iv = b"\x00" * 16
        while blk_cur + 8 <= blk_end:
            data_sz, zero_sz = struct.unpack(">II", xex_bytes[blk_cur:blk_cur + 8])
            blk_cur += 8
            if data_sz > 0 and src_cur + data_sz <= len(xex_bytes):
                chunk = xex_bytes[src_cur:src_cur + data_sz]
                if enc_type == 1 and (data_sz % 16) == 0:
                    dec = aes_cbc_decrypt(session_key, iv, chunk)
                    iv = chunk[-16:]
                    pe_image.extend(dec)
                else:
                    pe_image.extend(chunk)
                src_cur += data_sz
            if zero_sz > 0:
                pe_image.extend(b"\x00" * zero_sz)

    funcs = set()
    if len(pe_image) >= 0x100 and pe_image[:2] == b"MZ":
        e_lfanew = struct.unpack("<I", pe_image[0x3C:0x40])[0]
        if e_lfanew + 24 <= len(pe_image) and pe_image[e_lfanew:e_lfanew + 4] == b"PE\x00\x00":
            num_sec = struct.unpack("<H", pe_image[e_lfanew + 6:e_lfanew + 8])[0]
            opt_sz = struct.unpack("<H", pe_image[e_lfanew + 20:e_lfanew + 22])[0]
            sec_tbl = e_lfanew + 24 + opt_sz
            for i in range(num_sec):
                off = sec_tbl + i * 40
                if off + 40 > len(pe_image):
                    break
                name = pe_image[off:off + 8].rstrip(b"\x00")
                vsize, vaddr, rsize = struct.unpack("<III", pe_image[off + 8:off + 20])
                if name == b".pdata":
                    pdata_end = min(len(pe_image), vaddr + max(vsize, rsize))
                    # Xenon .pdata entries are big-endian RUNTIME_FUNCTIONs
                    # (BeginAddress, PrologLen|FunctionLen, UnwindInfo). Parsed
                    # little-endian this loop found 0 of the 77295 records in
                    # default.xex, so the registry below was TOML-only. Try both
                    # and keep whichever yields plausible entries, so a
                    # little-endian image cannot regress silently.
                    for endian in (">", "<"):
                        found = set()
                        for p in range(vaddr, pdata_end - 8, 8):
                            b_addr = struct.unpack(endian + "I", pe_image[p:p + 4])[0]
                            if image_base <= b_addr < image_base + len(pe_image):
                                found.add(b_addr)
                        if len(found) > len(funcs):
                            funcs = found
    return sorted(funcs)


def _sh(cmd, **kw):
    """Run a command, never raise. Returns (rc, stdout+stderr)."""
    try:
        res = subprocess.run(cmd, capture_output=True, text=True, **kw)
        return res.returncode, (res.stdout or "") + (res.stderr or "")
    except Exception as exc:  # noqa: BLE001 - diagnostics only
        return 1, f"{type(exc).__name__}: {exc}"


def report_environment():
    """Print what the box gives codegen: cores, memory, swap. Never raises."""
    try:
        cores = os.cpu_count()
    except Exception:  # noqa: BLE001
        cores = "?"
    mem = {}
    try:
        with open("/proc/meminfo", "r", encoding="utf-8") as f:
            for line in f:
                key, _, rest = line.partition(":")
                if key in ("MemTotal", "MemAvailable", "SwapTotal", "SwapFree"):
                    mem[key] = rest.strip()
    except OSError:
        pass
    _, swap = _sh(["swapon", "--show", "--noheadings", "--bytes"])
    print(f"env: cores={cores} " + " ".join(f"{k}={v}" for k, v in mem.items()))
    print(f"env: swap in use: {swap.strip() or 'none'}")
    # The codegen tool is a host binary run on whatever CPU the runner has. A
    # binary built for a newer CPU dies with SIGILL before it prints anything
    # (run #195: exit -4, 0.2s, no output), so record the baseline next to the
    # memory numbers.
    try:
        with open("/proc/cpuinfo", "r", encoding="utf-8") as f:
            text = f.read()
        cpu, flags = "?", set()
        for line in text.splitlines():
            if line.startswith("model name") and cpu == "?":
                cpu = line.partition(":")[2].strip()
            elif line.startswith("flags"):
                flags = set(line.partition(":")[2].split())
                break
        print(f"env: cpu={cpu}")
        print(f"env: avx2={'avx2' in flags} avx512f={'avx512f' in flags}")
    except OSError:
        pass


def ensure_swap(target_gb=4):
    """Add a swapfile for codegen's peak memory. Never fatal, never raises.

    Codegen holds the whole function graph and every generated file in memory
    until its write phase. On a small CI runner that is the difference between a
    slow pass and std::bad_alloc. The runner image already has /swapfile mounted,
    so this uses a separate path; falling over the image's own file fails with
    "fallocate: Text file busy" (run #192).
    """
    if not sys.platform.startswith("linux"):
        print("swap: skipped (not Linux)")
        return
    rc, out = _sh(["sudo", "-n", "true"])
    if rc != 0:
        print("swap: skipped (no passwordless sudo)")
        return
    _, before = _sh(["swapon", "--show", "--noheadings", "--bytes"])
    print(f"swap before: {before.strip() or 'none'}")
    for candidate in ("/mnt", "/tmp"):
        try:
            if shutil.disk_usage(candidate).free < (target_gb + 1) * 1024**3:
                continue
        except OSError:
            continue
        path = os.path.join(candidate, "swapfile-codegen")
        rc, out = _sh(["sudo", "fallocate", "-l", f"{target_gb}G", path])
        if rc != 0:
            rc, out = _sh(["sudo", "dd", "if=/dev/zero", f"of={path}", "bs=1M",
                           f"count={target_gb * 1024}", "status=none"])
        if rc != 0:
            print(f"swap: could not create {path}: {out.strip()[:200]}")
            continue
        _sh(["sudo", "chmod", "600", path])
        rc, out = _sh(["sudo", "mkswap", path])
        if rc != 0:
            print(f"swap: mkswap failed for {path}: {out.strip()[:200]}")
            continue
        rc, out = _sh(["sudo", "swapon", path])
        print(f"swap: {'added ' + str(target_gb) + 'G at ' + path if rc == 0 else 'swapon failed: ' + out.strip()[:200]}")
        break
    else:
        print("swap: no candidate disk had room; continuing without extra swap")
    _, after = _sh(["swapon", "--show", "--noheadings", "--bytes"])
    print(f"swap after: {after.strip() or 'none'}")


def run_codegen(cmd, cwd):
    """Run one codegen invocation and report its wall time and peak memory."""
    started = time.time()
    # stdbuf keeps the child's output line-buffered so a crash by signal still
    # shows the last thing it printed; a signal kills the process before its
    # block-buffered stdout is flushed, which is why #195 left no output at all.
    if shutil.which("stdbuf"):
        cmd = ["stdbuf", "-oL", "-eL"] + list(cmd)
    res = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    elapsed = time.time() - started
    peak_kb = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss
    how = f"exit {res.returncode}"
    if res.returncode < 0:
        import signal as _signal
        try:
            how = f"killed by {_signal.Signals(-res.returncode).name} ({res.returncode})"
        except ValueError:
            how = f"killed by signal {-res.returncode}"
    print(f"codegen: {' '.join(cmd)} (cwd {cwd}) -> {how} "
          f"in {elapsed:.1f}s, peak child RSS {peak_kb / 1024:.0f} MB")
    return res


def main():
    report_environment()
    ensure_swap()
    xex_abs = os.path.abspath("game_bin/default.xex")
    out_abs = os.path.abspath("generated_src")
    stage_abs = os.path.abspath("tools/recomp_stage")
    os.makedirs(out_abs, exist_ok=True)
    os.makedirs(stage_abs, exist_ok=True)

    with open(xex_abs, "rb") as f:
        xex_bytes = f.read()
    xex_sha256 = hashlib.sha256(xex_bytes).hexdigest()

    repo_files = []
    for root, dirs, files in os.walk("upstream/rexglue-sdk"):
        dirs[:] = [d for d in dirs if d not in (".git", "thirdparty")]
        for fn in files:
            repo_files.append(os.path.join(root, fn))

    all_tomls = sorted([p for p in repo_files if p.endswith(".toml")])
    func_addrs = set(extract_pdata_functions_from_xex(xex_bytes))

    for tf in all_tomls:
        with open(tf, "r", encoding="utf-8", errors="ignore") as f:
            content = f.read()
        for addr_str in re.findall(r"0x8[0-9a-fA-F]{7}", content):
            func_addrs.add(int(addr_str, 16))

    # The codegen input is this repository's own manifest, never a TOML found in
    # the SDK tree: the SDK ships example projects, and a scan that picked one of
    # them generated code for the wrong game without failing.
    manifest_toml = os.path.abspath("tw2_manifest.toml") if os.path.isfile("tw2_manifest.toml") else None
    project_toml = manifest_toml

    sorted_funcs = sorted(func_addrs)
    print(f"Total merged functions (TOML + PE .pdata): {len(sorted_funcs)}")

    rex_bin = find_rexglue_binary()
    if rex_bin:
        rc, version = _sh([rex_bin, "--version"])
        if rc != 0:
            version = f"<--version failed rc={rc}>"
        try:
            with open(rex_bin, "rb") as f:
                digest = hashlib.sha256(f.read()).hexdigest()[:16]
        except OSError:
            digest = "?"
        print(f"codegen binary: {rex_bin} version={version.strip() or '?'} sha256={digest}")
    codegen_ran = False

    if rex_bin and os.path.isfile(rex_bin):
        if manifest_toml:
            # A manifest carries its own paths, and they are the repository's
            # (game_bin/default.xex -> generated_src), so it is run as committed
            # from the repository root. Patching it to a staging directory would
            # put the generated C++ where CMake's generated_src glob never looks.
            run_dir = os.path.dirname(manifest_toml)
            gen_root = out_abs
            commands = [
                [rex_bin, "codegen", manifest_toml, "-f"],
                [rex_bin, "codegen", manifest_toml],
            ]
        else:
            cfg_dir = os.path.dirname(project_toml) if project_toml else os.path.abspath("upstream/rexglue-sdk")
            patched_cfg = os.path.join(cfg_dir, "tw2_android_autogen.toml")

            if project_toml and os.path.isfile(project_toml):
                with open(project_toml, "r", encoding="utf-8", errors="ignore") as f:
                    cfg_text = f.read()
                cfg_text = re.sub(r'(?m)^(\s*(?:xex_path|file_path)\s*=\s*).*$', f'\\1"{xex_abs}"', cfg_text)
                cfg_text = re.sub(r'(?m)^(\s*out_directory_path\s*=\s*).*$', f'\\1"{stage_abs}"', cfg_text)
                cfg_text = re.sub(r'(?m)^(\s*sha256\s*=\s*).*$', f'\\1"{xex_sha256}"', cfg_text)

                def _abs_rel_toml(match):
                    key_part = match.group(1)
                    rel_val = match.group(2)
                    cand = os.path.abspath(os.path.join(cfg_dir, rel_val))
                    if os.path.exists(cand):
                        return f'{key_part}"{cand}"'
                    return match.group(0)

                cfg_text = re.sub(r'(?m)^(\s*[a-zA-Z0-9_]+\s*=\s*)"([^"]+\.toml)"', _abs_rel_toml, cfg_text)
            else:
                cfg_text = (
                    f'name = "witcher2"\n'
                    f'file_path = "{xex_abs}"\n'
                    f'out_directory_path = "{stage_abs}"\n'
                )

            with open(patched_cfg, "w", encoding="utf-8") as f:
                f.write(cfg_text)

            run_dir = cfg_dir
            gen_root = stage_abs
            commands = [
                [rex_bin, "codegen", patched_cfg, "--force"],
                [rex_bin, "codegen", patched_cfg],
                [rex_bin, "codegen", "-c", patched_cfg, "--force"],
                [rex_bin, "codegen", "-c", patched_cfg],
            ]

        before = set(
            p
            for p in glob.glob(os.path.join(gen_root, "**/*"), recursive=True)
            if os.path.isfile(p)
        )
        for cmd in commands:
            res = run_codegen(cmd, run_dir)
            if res.stdout:
                print(res.stdout[-4000:])
            if res.stderr:
                print(res.stderr[-4000:])
            gen_files = [
                p
                for p in glob.glob(os.path.join(gen_root, "**/*"), recursive=True)
                if os.path.isfile(p) and p.endswith((".cpp", ".h")) and p not in before
            ]
            print(f"codegen: {len(gen_files)} new generated source file(s) under {gen_root}")
            if len(gen_files) > 0:
                codegen_ran = True
                break
        else:
            print("codegen: no generated sources; the build will link without the game code")

    addr_array_body = ",\n    ".join(f"0x{a:08X}u" for a in sorted_funcs) if sorted_funcs else "0x82880808u"

    with open(os.path.join(out_abs, "tw2_recomp_init.cpp"), "w", encoding="utf-8") as f:
        f.write(
            f'#include <algorithm>\n'
            f'#include <cstdint>\n'
            f'#include <android/log.h>\n'
            f'#include "ppc_runtime.h"\n\n'
            f'using RecompFuncPtr = void (*)(PPCContext* ctx, uint8_t* base);\n\n'
            f'static constexpr uint32_t kMappedFuncAddrs[] = {{\n'
            f'    {addr_array_body}\n'
            f'}};\n\n'
            f'extern "C" uint32_t TW2_GetMappedFunctionCount() {{ return {len(sorted_funcs)}u; }}\n'
            f'extern "C" bool TW2_IsDirectCodegenActive() {{ return {str(codegen_ran).lower()}; }}\n\n'
            f'extern "C" bool TW2_IsKnownFunctionAddress(uint32_t guest_addr) {{\n'
            f'    const uint32_t* begin = kMappedFuncAddrs;\n'
            f'    const uint32_t* end = kMappedFuncAddrs + (sizeof(kMappedFuncAddrs) / sizeof(kMappedFuncAddrs[0]));\n'
            f'    return std::binary_search(begin, end, guest_addr);\n'
            f'}}\n\n'
            f'extern "C" RecompFuncPtr TW2_LookupRecompiledFunc(uint32_t guest_addr) {{\n'
            f'    (void)guest_addr;\n'
            f'    return nullptr;\n'
            f'}}\n\n'
            f'extern "C" void TW2_Recomp_BootEntry() {{\n'
            f'    __android_log_print(ANDROID_LOG_INFO, "Witcher2Port",\n'
            f'        "TW2 Recomp Registry Ready | MappedFuncs=%u | DirectCodegen=%d",\n'
            f'        TW2_GetMappedFunctionCount(), (int)TW2_IsDirectCodegenActive());\n'
            f'}}\n'
        )


if __name__ == "__main__":
    main()
