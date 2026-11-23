import glob
import hashlib
import os
import re
import stat
import struct
import subprocess


# Address maps and port patches are tied to this exact upstream executable.
SUPPORTED_XEX_SHA256 = "bea7c7d831ce285785fd47e2f7f0835db29316b216459d8d249ed0255f3c8ad0"


def require_supported_input(digest):
    if digest != SUPPORTED_XEX_SHA256:
        raise ValueError(
            "Unverified XEX build: " + digest + ". Refusing to reuse upstream address maps. "
            "A version-specific map must be validated before codegen."
        )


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
                    # PE headers are little-endian; Xenon .pdata records are big-endian.
                    # Use the section's raw file offset, not its virtual RVA.
                    raw_offset = struct.unpack("<I", pe_image[off + 20:off + 24])[0]
                    pdata_end = min(len(pe_image), raw_offset + min(vsize, rsize))
                    for p in range(raw_offset, pdata_end - 7, 8):
                        b_addr, u_info = struct.unpack(">II", pe_image[p:p + 8])
                        if image_base <= b_addr < image_base + len(pe_image):
                            funcs.add(b_addr)
    return sorted(funcs)


def main():
    xex_abs = os.path.abspath("game_bin/default.xex")
    out_abs = os.path.abspath("generated_src")
    stage_abs = os.path.abspath("tools/recomp_stage")
    with open(xex_abs, "rb") as f:
        xex_bytes = f.read()
    xex_sha256 = hashlib.sha256(xex_bytes).hexdigest()
    require_supported_input(xex_sha256)
    os.makedirs(out_abs, exist_ok=True)
    os.makedirs(stage_abs, exist_ok=True)

    repo_files = []
    for root, dirs, files in os.walk("upstream/witcher2nx"):
        dirs[:] = [d for d in dirs if d not in (".git", "thirdparty")]
        for fn in files:
            repo_files.append(os.path.join(root, fn))

    all_tomls = sorted([p for p in repo_files if p.endswith(".toml")])
    func_addrs = set(extract_pdata_functions_from_xex(xex_bytes))
    project_toml = None

    for tf in all_tomls:
        with open(tf, "r", encoding="utf-8", errors="ignore") as f:
            content = f.read()
        if any(k in content for k in ("name", "project_name", "out_directory_path", "xex_path", "file_path")):
            project_toml = os.path.abspath(tf)
        for addr_str in re.findall(r"0x8[0-9a-fA-F]{7}", content):
            func_addrs.add(int(addr_str, 16))

    sorted_funcs = sorted(func_addrs)
    print(f"Total merged functions (TOML + PE .pdata): {len(sorted_funcs)}")

    rex_bin = find_rexglue_binary()
    codegen_ran = False

    if rex_bin and os.path.isfile(rex_bin):
        cfg_dir = os.path.dirname(project_toml) if project_toml else os.path.abspath("upstream/witcher2nx")
        patched_cfg = os.path.join(cfg_dir, "tw2_android_autogen.toml")

        if project_toml and os.path.isfile(project_toml):
            with open(project_toml, "r", encoding="utf-8", errors="ignore") as f:
                cfg_text = f.read()
            cfg_text = re.sub(r'(?m)^(\s*(?:xex_path|file_path)\s*=\s*).*$', f'\\1"{xex_abs}"', cfg_text)
            cfg_text = re.sub(r'(?m)^(\s*out_directory_path\s*=\s*).*$', f'\\1"{stage_abs}"', cfg_text)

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
        ]:
            res = subprocess.run(cmd, cwd=cfg_dir, capture_output=True, text=True)
            gen_files = [p for p in glob.glob(os.path.join(stage_abs, "**/*"), recursive=True) if os.path.isfile(p)]
            if res.returncode == 0 and len(gen_files) > 0:
                codegen_ran = True
                break

    print(f"Codegen process produced files: {codegen_ran}. Direct runtime dispatch remains unavailable.")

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
            # This registry still returns nullptr below. Source generation is not
            # executable dispatch, even if the codegen process succeeded.
            f'extern "C" bool TW2_IsDirectCodegenActive() {{ return false; }}\n\n'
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
