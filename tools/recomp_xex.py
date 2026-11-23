import glob
import hashlib
import os
import re
import stat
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

    for root, dirs, files in os.walk("upstream/witcher2nx"):
        dirs[:] = [d for d in dirs if d not in (".git", "thirdparty")]
        if "rexglue" in files:
            full = os.path.join(root, "rexglue")
            os.chmod(full, os.stat(full).st_mode | stat.S_IEXEC)
            return os.path.abspath(full)

    for root, dirs, files in os.walk("tools/rexglue-host-build"):
        dirs[:] = [d for d in dirs if d not in (".git", "thirdparty")]
        if "rexglue" in files:
            full = os.path.join(root, "rexglue")
            os.chmod(full, os.stat(full).st_mode | stat.S_IEXEC)
            return os.path.abspath(full)

    return ""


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
    print("Witcher2nx repo files:", sorted(repo_files)[:60])

    all_tomls = [p for p in repo_files if p.endswith(".toml")]
    print("Discovered TOML files:", all_tomls)

    func_addrs = []
    project_toml = None
    functions_toml = None

    for tf in all_tomls:
        with open(tf, "r", encoding="utf-8", errors="ignore") as f:
            content = f.read()
        if any(k in content for k in ("project_name", "out_directory_path", "xex_path", "file_path")):
            project_toml = os.path.abspath(tf)
        found_in_file = re.findall(r"0x8[0-9a-fA-F]{7}", content)
        if len(found_in_file) > 100:
            functions_toml = os.path.abspath(tf)
        for addr_str in found_in_file:
            func_addrs.append(int(addr_str, 16))

    func_addrs = sorted(set(func_addrs))
    print(f"Project TOML: {project_toml} | Functions TOML: {functions_toml} | Total Funcs: {len(func_addrs)}")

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
            cfg_text = re.sub(r'(?m)^(\s*(?:xex_path|file_path)\s*=\s*).*$', f'\\1"{xex_abs}"', cfg_text)
            cfg_text = re.sub(r'(?m)^(\s*out_directory_path\s*=\s*).*$', f'\\1"{stage_abs}"', cfg_text)
            cfg_text = re.sub(r'(?m)^(\s*sha256\s*=\s*).*$', f'\\1"{xex_sha256}"', cfg_text)
        else:
            cfg_text = (
                f'project_name = "witcher2"\n'
                f'xex_path = "{xex_abs}"\n'
                f'file_path = "{xex_abs}"\n'
                f'out_directory_path = "{stage_abs}"\n'
                f'sha256 = "{xex_sha256}"\n'
            )
            if functions_toml:
                cfg_text += f'functions_file_path = "{functions_toml}"\n'

        with open(patched_cfg, "w", encoding="utf-8") as f:
            f.write(cfg_text)

        for cmd in [
            [rex_bin, "codegen", patched_cfg, "--force"],
            [rex_bin, "codegen", patched_cfg],
            [rex_bin, "codegen", "--config", patched_cfg, "--force"],
            [rex_bin, "codegen", "--config", patched_cfg],
        ]:
            res = subprocess.run(cmd, cwd=cfg_dir, capture_output=True, text=True)
            print("CMD:", " ".join(cmd), "-> RC:", res.returncode)
            if res.stdout:
                print("STDOUT:", res.stdout[:1000])
            if res.stderr:
                print("STDERR:", res.stderr[:1000])
            gen_files = [p for p in glob.glob(os.path.join(stage_abs, "**/*"), recursive=True) if os.path.isfile(p)]
            if len(gen_files) > 0:
                codegen_ran = True
                print(f"Generated {len(gen_files)} C++ files! Sample:", gen_files[:10])
                for sample in sorted(gen_files)[:2]:
                    with open(sample, "r", encoding="utf-8", errors="ignore") as sf:
                        print(f"--- SAMPLE {os.path.basename(sample)} ---")
                        print("".join(sf.readlines()[:35]))
                break

    addr_array_body = ",\n    ".join(f"0x{a:08X}u" for a in func_addrs) if func_addrs else "0x82880808u"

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
            f'extern "C" uint32_t TW2_GetMappedFunctionCount() {{ return {len(func_addrs)}u; }}\n'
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
