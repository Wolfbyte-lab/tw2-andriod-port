import glob
import hashlib
import os
import re
import stat
import struct
import subprocess


def find_rexglue_binary():
    candidates = [
        "upstream/witcher2nx/sdk/out/linux-amd64/rexglue",
        "tools/rexglue-host-build/out/linux-amd64/rexglue",
    ]
    for path in candidates:
        if os.path.isfile(path):
            os.chmod(path, os.stat(path).st_mode | stat.S_IEXEC)
            return os.path.abspath(path)

    for root_dir in ("upstream/witcher2nx", "tools/rexglue-host-build"):
        for root, dirs, files in os.walk(root_dir):
            dirs[:] = [d for d in dirs if d not in (".git", "thirdparty")]
            if "rexglue" in files:
                full = os.path.join(root, "rexglue")
                os.chmod(full, os.stat(full).st_mode | stat.S_IEXEC)
                return os.path.abspath(full)
    return ""


def extract_pdata_functions_from_xex(xex_bytes):
    if len(xex_bytes) < 0x100 or xex_bytes[:4] != b"XEX2":
        return []

    pe_offset = struct.unpack(">I", xex_bytes[8:12])[0]
    sec_offset = struct.unpack(">I", xex_bytes[16:20])[0]
    hdr_count = struct.unpack(">I", xex_bytes[20:24])[0]

    image_base = 0x82000000
    image_size = 0x02000000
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
        elif key == 0x000003FF:
            fmt_offset = val

    # Scan raw XEX payload for Xbox 360 .pdata RUNTIME_FUNCTION entries:
    # (BeginAddress in [image_base, image_base+image_size], EndAddress > BeginAddress)
    funcs = set()
    end_limit = image_base + max(image_size, 0x02000000)
    data = xex_bytes[pe_offset:] if pe_offset < len(xex_bytes) else xex_bytes
    for off in range(0, len(data) - 8, 4):
        begin_addr, end_addr = struct.unpack(">II", data[off:off + 8])
        if (
            image_base <= begin_addr < end_limit
            and begin_addr < end_addr <= begin_addr + 0x40000
            and (begin_addr & 3) == 0
            and (end_addr & 3) == 0
        ):
            funcs.add(begin_addr)
    return sorted(funcs)


def main():
    xex_abs = os.path.abspath("game_bin/default.xex")
    out_abs = os.path.abspath("generated_src")
    stage_abs = os.path.abspath("tools/recomp_stage")
    os.makedirs(out_abs, exist_ok=True)
    os.makedirs(stage_abs, exist_ok=True)

    with open(xex_abs, "rb") as f:
        xex_bytes = f.read()
    xex_sha256 = hashlib.sha256(xex_bytes).hexdigest()

    repo_files = []
    for root, dirs, files in os.walk("upstream/witcher2nx"):
        dirs[:] = [d for d in dirs if d not in (".git", "thirdparty")]
        for fn in files:
            repo_files.append(os.path.join(root, fn))

    all_tomls = sorted([p for p in repo_files if p.endswith(".toml")])
    print("Discovered TOML files:", all_tomls)

    func_addrs = set(extract_pdata_functions_from_xex(xex_bytes))
    project_toml = None

    for tf in all_tomls:
        with open(tf, "r", encoding="utf-8", errors="ignore") as f:
            content = f.read()
        print(f"--- TOML {tf} (first 25 lines) ---")
        print("\n".join(content.splitlines()[:25]))

        if any(k in content for k in ("name", "project_name", "out_directory_path", "xex_path", "file_path")):
            project_toml = os.path.abspath(tf)

        for addr_str in re.findall(r"0x8[0-9a-fA-F]{7}", content):
            func_addrs.add(int(addr_str, 16))

    sorted_funcs = sorted(func_addrs)
    print(f"Total merged functions (TOML + XEX2): {len(sorted_funcs)}")

    rex_bin = find_rexglue_binary()
    print(f"Resolved REX_BIN: '{rex_bin}'")
    codegen_ran = False

    if rex_bin and os.path.isfile(rex_bin):
        h_res = subprocess.run([rex_bin, "codegen", "--help"], capture_output=True, text=True)
        print("=== rexglue codegen --help ===")
        print(((h_res.stdout or "") + "\n" + (h_res.stderr or ""))[:1200])

        cfg_dir = os.path.dirname(project_toml) if project_toml else os.path.abspath("upstream/witcher2nx")
        patched_cfg = os.path.join(cfg_dir, "tw2_android_autogen.toml")

        if project_toml and os.path.isfile(project_toml):
            with open(project_toml, "r", encoding="utf-8", errors="ignore") as f:
                cfg_text = f.read()

            # Preserve exact schema of witcher2nx TOML and only update paths/hash
            cfg_text = re.sub(r'(?m)^(\s*(?:xex_path|file_path)\s*=\s*).*$', f'\\1"{xex_abs}"', cfg_text)
            cfg_text = re.sub(r'(?m)^(\s*out_directory_path\s*=\s*).*$', f'\\1"{stage_abs}"', cfg_text)
            cfg_text = re.sub(r'(?m)^(\s*sha256\s*=\s*).*$', f'\\1"{xex_sha256}"', cfg_text)

            # Resolve relative helper TOML paths to absolute paths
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

        for cmd in [
            [rex_bin, "codegen", patched_cfg, "--force"],
            [rex_bin, "codegen", patched_cfg],
            [rex_bin, "codegen", "-c", patched_cfg, "--force"],
            [rex_bin, "codegen", "-c", patched_cfg],
            [rex_bin, "codegen", "--config", patched_cfg],
        ]:
            res = subprocess.run(cmd, cwd=cfg_dir, capture_output=True, text=True)
            print("CMD:", " ".join(cmd), "-> RC:", res.returncode)
            if res.stdout:
                print("STDOUT:", res.stdout[:800])
            if res.stderr:
                print("STDERR:", res.stderr[:800])
            gen_files = [p for p in glob.glob(os.path.join(stage_abs, "**/*"), recursive=True) if os.path.isfile(p)]
            if len(gen_files) > 0:
                codegen_ran = True
                print(f"Generated {len(gen_files)} C++ files! Sample:", gen_files[:8])
                break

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
