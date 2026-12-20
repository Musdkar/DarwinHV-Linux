#!/usr/bin/env python3
"""Minimal COFF x86_64 .obj -> Windows PE32+ (.exe) linker for freestanding C tests.
Supports .text, .rdata, .data, .bss, IMAGE_REL_AMD64_REL32/ADDR64/ADDR32NB,
and __imp_<FuncName> imports via a simple DLL-export mapping table.
"""
import struct, sys

IMAGE_BASE = 0x140000000
SECT_ALIGN = 0x1000
FILE_ALIGN = 0x200

IMPORT_MAP = {
    # kernel32.dll
    "ExitProcess": "kernel32.dll",
    "GetStdHandle": "kernel32.dll",
    "WriteFile": "kernel32.dll",
    "GetModuleHandleA": "kernel32.dll",
    "GetTickCount64": "kernel32.dll",
    "Sleep": "kernel32.dll",
    # user32.dll
    "RegisterClassExA": "user32.dll",
    "CreateWindowExA": "user32.dll",
    "ShowWindow": "user32.dll",
    "UpdateWindow": "user32.dll",
    "PeekMessageA": "user32.dll",
    "TranslateMessage": "user32.dll",
    "DispatchMessageA": "user32.dll",
    "DefWindowProcA": "user32.dll",
    "DestroyWindow": "user32.dll",
    # d3d11.dll
    "D3D11CreateDeviceAndSwapChain": "d3d11.dll",
    "D3D11CreateDevice": "d3d11.dll",
    # dxgi.dll
    "CreateDXGIFactory1": "dxgi.dll",
}

def align(v, a):
    return (v + a - 1) & ~(a - 1)

def parse_coff(data):
    machine, nsects, ts, sym_off, nsyms, opt_sz, chars = struct.unpack_from("<HHIIIHH", data, 0)
    assert machine == 0x8664, f"Expected AMD64 COFF (0x8664), got 0x{machine:x}"

    strtab_off = sym_off + nsyms * 18
    strtab_sz = struct.unpack_from("<I", data, strtab_off)[0]
    strtab = data[strtab_off:strtab_off + strtab_sz]

    def read_name(raw8):
        if raw8[:4] == b"\x00\x00\x00\x00":
            off = struct.unpack_from("<I", raw8, 4)[0]
            end = strtab.index(b"\x00", off)
            return strtab[off:end].decode("ascii", errors="replace")
        return raw8.rstrip(b"\x00").decode("ascii", errors="replace")

    sects = []
    pos = 20 + opt_sz
    for i in range(nsects):
        raw_name = data[pos:pos+8]
        vsize, vaddr, raw_sz, raw_off, rel_off, lno_off, nrel, nlno, s_chars = struct.unpack_from("<IIIIIIHHI", data, pos+8)
        name = read_name(raw_name)
        sdata = bytearray(data[raw_off:raw_off+raw_sz]) if raw_off and raw_sz else bytearray(vsize)
        rels = []
        rpos = rel_off
        for _ in range(nrel):
            r_va, r_sym, r_type = struct.unpack_from("<IIH", data, rpos)
            rels.append((r_va, r_sym, r_type))
            rpos += 10
        sects.append({
            "idx": i + 1, "name": name, "data": sdata, "size": max(len(sdata), vsize),
            "chars": s_chars, "rels": rels, "is_bss": (raw_off == 0 and raw_sz == 0)
        })
        pos += 40

    syms = []
    i = 0
    while i < nsyms:
        off = sym_off + i * 18
        raw_name = data[off:off+8]
        val, sect_num, stype, sclass, naux = struct.unpack_from("<IhHBB", data, off+8)
        name = read_name(raw_name)
        syms.append({"idx": i, "name": name, "val": val, "sect": sect_num, "class": sclass})
        for _ in range(naux):
            syms.append(None)
        i += 1 + naux

    return sects, syms

def build_pe64(obj_path, out_path, entry_name="mainCRTStartup"):
    sects, syms = parse_coff(open(obj_path, "rb").read())

    # Group non-debug/non-discardable sections into .text, .rdata, .data
    buckets = {".text": [], ".rdata": [], ".data": []}
    for s in sects:
        ch = s["chars"]
        # Skip discardable / metadata sections (.drectve, .llvm_addrsig, .pdata, .xdata, .debug*)
        if ch & 0x02000000 or s["name"].startswith((".drectve", ".llvm", ".debug", ".pdata", ".xdata", ".chks64", ".comment")):
            continue
        if s["size"] == 0:
            continue
        if ch & 0x20000000:      # EXECUTE
            buckets[".text"].append(s)
        elif ch & 0x80000000:    # WRITE
            buckets[".data"].append(s)
        else:
            buckets[".rdata"].append(s)

    # Collect required imports from unresolved symbols referenced by relocations
    used_syms = set()
    for blist in buckets.values():
        for s in blist:
            for _, sym_idx, _ in s["rels"]:
                used_syms.add(sym_idx)

    imports_by_dll = {}
    imp_sym_names = {}  # sym_idx -> (dll, func, is_imp_slot)
    for idx in used_syms:
        sym = syms[idx]
        if sym["sect"] == 0:
            nm = sym["name"]
            if nm.startswith("__imp_"):
                fn = nm[len("__imp_"):]
                is_slot = True
            else:
                fn = nm
                is_slot = False
            if fn not in IMPORT_MAP:
                raise RuntimeError(f"Unresolved external symbol: {nm}")
            dll = IMPORT_MAP[fn]
            imports_by_dll.setdefault(dll, [])
            if fn not in imports_by_dll[dll]:
                imports_by_dll[dll].append(fn)
            imp_sym_names[idx] = (dll, fn, is_slot)

    # Layout merged sections
    cur_rva = 0x1000
    pe_sects = []
    sect_rva = {}   # coff sect idx -> rva

    for bname, s_chars in [
        (".text",  0x60000020),  # CODE | EXECUTE | READ
        (".rdata", 0x40000040),  # INITIALIZED_DATA | READ
        (".data",  0xC0000040),  # INITIALIZED_DATA | READ | WRITE
    ]:
        buf = bytearray()
        for s in buckets[bname]:
            # 16-byte align each sub-section
            pad = align(len(buf), 16) - len(buf)
            buf.extend(b"\x00" * pad)
            sect_rva[s["idx"]] = cur_rva + len(buf)
            buf.extend(s["data"])
            if len(s["data"]) < s["size"]:
                buf.extend(b"\x00" * (s["size"] - len(s["data"])))
        if bname == ".text":
            # Add JMP [RIP+disp] thunks for non-__imp_ direct calls if any
            direct_thunks = {}
            for idx, (dll, fn, is_slot) in imp_sym_names.items():
                if not is_slot and (dll, fn) not in direct_thunks:
                    pad = align(len(buf), 16) - len(buf)
                    buf.extend(b"\x00" * pad)
                    direct_thunks[(dll, fn)] = (cur_rva + len(buf), len(buf))
                    buf.extend(b"\xFF\x25\x00\x00\x00\x00")
        pe_sects.append({"name": bname, "rva": cur_rva, "data": buf, "chars": s_chars})
        cur_rva = align(cur_rva + max(len(buf), 1), SECT_ALIGN)

    # Build .idata section (Import Directory + ILT + IAT + Hint/Name + DLL names)
    idata_rva = cur_rva
    dll_list = sorted(imports_by_dll.keys())
    idata = bytearray()

    # Reserve import descriptors (len(dll_list) + 1) * 20 bytes
    desc_off = 0
    idata.extend(b"\x00" * ((len(dll_list) + 1) * 20))

    # Reserve IAT & ILT tables (8-byte aligned)
    iat_rva_map = {}  # (dll, fn) -> RVA of IAT slot
    dll_ilt_rva = {}
    dll_iat_rva = {}
    for dll in dll_list:
        idata.extend(b"\x00" * (align(len(idata), 8) - len(idata)))
        dll_ilt_rva[dll] = idata_rva + len(idata)
        idata.extend(b"\x00" * ((len(imports_by_dll[dll]) + 1) * 8))
    for dll in dll_list:
        idata.extend(b"\x00" * (align(len(idata), 8) - len(idata)))
        dll_iat_rva[dll] = idata_rva + len(idata)
        for j, fn in enumerate(imports_by_dll[dll]):
            iat_rva_map[(dll, fn)] = dll_iat_rva[dll] + j * 8
        idata.extend(b"\x00" * ((len(imports_by_dll[dll]) + 1) * 8))

    # Write DLL names and Hint/Name entries, then backfill descriptors, ILT, IAT
    for di, dll in enumerate(dll_list):
        dll_name_rva = idata_rva + len(idata)
        idata.extend(dll.encode("ascii") + b"\x00")
        if len(idata) & 1:
            idata.append(0)
        for fi, fn in enumerate(imports_by_dll[dll]):
            hn_rva = idata_rva + len(idata)
            idata.extend(struct.pack("<H", 0) + fn.encode("ascii") + b"\x00")
            if len(idata) & 1:
                idata.append(0)
            struct.pack_into("<Q", idata, (dll_ilt_rva[dll] - idata_rva) + fi * 8, hn_rva)
            struct.pack_into("<Q", idata, (dll_iat_rva[dll] - idata_rva) + fi * 8, hn_rva)
        struct.pack_into("<IIIII", idata, desc_off + di * 20,
                         dll_ilt_rva[dll], 0, 0, dll_name_rva, dll_iat_rva[dll])

    pe_sects.append({"name": ".idata", "rva": idata_rva, "data": idata, "chars": 0xC0000040})
    size_of_image = align(idata_rva + len(idata), SECT_ALIGN)

    # Patch direct JMP thunks in .text
    text_buf = pe_sects[0]["data"]
    for (dll, fn), (thunk_rva, thunk_off) in direct_thunks.items():
        disp = iat_rva_map[(dll, fn)] - (thunk_rva + 6)
        struct.pack_into("<i", text_buf, thunk_off + 2, disp)

    # Resolve symbol RVA helper
    def sym_rva(sym_idx):
        sym = syms[sym_idx]
        if sym["sect"] > 0:
            return sect_rva[sym["sect"]] + sym["val"]
        dll, fn, is_slot = imp_sym_names[sym_idx]
        if is_slot:
            return iat_rva_map[(dll, fn)]
        return direct_thunks[(dll, fn)][0]

    # Apply COFF relocations & collect 64-bit base relocations for .reloc
    reloc_rvas = []
    bucket_by_name = {s["name"]: s for s in pe_sects}
    for bname, blist in buckets.items():
        b_pe = bucket_by_name[bname]
        b_buf = b_pe["data"]
        b_rva = b_pe["rva"]
        for s in blist:
            s_base = sect_rva[s["idx"]]
            for r_va, r_sym, r_type in s["rels"]:
                target_rva = sym_rva(r_sym)
                patch_rva = s_base + r_va
                patch_off = patch_rva - b_rva
                if r_type == 1:    # IMAGE_REL_AMD64_ADDR64
                    addend = struct.unpack_from("<Q", b_buf, patch_off)[0]
                    struct.pack_into("<Q", b_buf, patch_off, IMAGE_BASE + target_rva + addend)
                    reloc_rvas.append(patch_rva)
                elif r_type == 3:  # IMAGE_REL_AMD64_ADDR32NB
                    addend = struct.unpack_from("<I", b_buf, patch_off)[0]
                    struct.pack_into("<I", b_buf, patch_off, target_rva + addend)
                elif 4 <= r_type <= 9:  # REL32 .. REL32_5
                    extra = r_type - 4
                    addend = struct.unpack_from("<i", b_buf, patch_off)[0]
                    disp = (target_rva - (patch_rva + 4 + extra)) + addend
                    struct.pack_into("<i", b_buf, patch_off, disp)
                else:
                    raise RuntimeError(f"Unsupported COFF reloc type {r_type} in {s['name']}")

    # Build .reloc section so Windows/Wine ASLR can relocate if needed
    reloc_rva = size_of_image
    reloc_data = bytearray()
    pages = {}
    for rva in sorted(reloc_rvas):
        pages.setdefault(rva & ~0xFFF, []).append(rva & 0xFFF)
    for page, offs in sorted(pages.items()):
        entries = [(0xA << 12) | o for o in offs]  # IMAGE_REL_BASED_DIR64
        if len(entries) & 1:
            entries.append(0)
        blk_sz = 8 + len(entries) * 2
        reloc_data.extend(struct.pack("<II", page, blk_sz))
        for e in entries:
            reloc_data.extend(struct.pack("<H", e))
    if reloc_data:
        pe_sects.append({"name": ".reloc", "rva": reloc_rva, "data": reloc_data, "chars": 0x42000040})
        size_of_image = align(reloc_rva + len(reloc_data), SECT_ALIGN)

    # Locate entry point
    entry_rva = None
    for sym in syms:
        if sym and sym["name"] == entry_name and sym["sect"] > 0:
            entry_rva = sect_rva[sym["sect"]] + sym["val"]
            break
    assert entry_rva is not None, f"Entry symbol {entry_name} not found"

    # Assemble PE32+ headers
    dos = bytearray(0x80)
    dos[0:2] = b"MZ"
    struct.pack_into("<I", dos, 0x3C, 0x80)

    n_pe_sects = len(pe_sects)
    headers_raw = align(0x80 + 4 + 20 + 240 + n_pe_sects * 40, FILE_ALIGN)

    # Assign raw file offsets
    cur_raw = headers_raw
    for s in pe_sects:
        s["raw_off"] = cur_raw
        s["raw_sz"] = align(max(len(s["data"]), 1), FILE_ALIGN)
        cur_raw += s["raw_sz"]

    # Data directories (16 entries x 8 bytes)
    dd = bytearray(16 * 8)
    struct.pack_into("<II", dd, 1 * 8, idata_rva, len(idata))             # IMPORT
    if reloc_data:
        struct.pack_into("<II", dd, 5 * 8, reloc_rva, len(reloc_data))    # BASERELOC

    coff_hdr = struct.pack("<HHIIIHH",
        0x8664, n_pe_sects, 0, 0, 0, 240, 0x0022)  # EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE

    opt_hdr = struct.pack("<HBBIIIIIQIIHHHHHHIIIIHHQQQQII",
        0x20B, 14, 0,
        pe_sects[0]["raw_sz"], 0, 0,
        entry_rva, pe_sects[0]["rva"],
        IMAGE_BASE, SECT_ALIGN, FILE_ALIGN,
        6, 0, 0, 0, 6, 0, 0,
        size_of_image, headers_raw, 0,
        3,       # IMAGE_SUBSYSTEM_WINDOWS_CUI (prints to stdout + can still open GUI HWND!)
        0x8160,  # HIGH_ENTROPY_VA | DYNAMIC_BASE | NX_COMPAT | TERMINAL_SERVER_AWARE
        0x100000, 0x1000, 0x100000, 0x1000, 0, 16) + dd

    sect_hdrs = bytearray()
    for s in pe_sects:
        nm = s["name"].encode("ascii")[:8].ljust(8, b"\x00")
        sect_hdrs.extend(nm + struct.pack("<IIIIIIHHI",
            len(s["data"]), s["rva"], s["raw_sz"], s["raw_off"], 0, 0, 0, 0, s["chars"]))

    out = bytearray()
    out.extend(dos)
    out.extend(b"PE\x00\x00")
    out.extend(coff_hdr)
    out.extend(opt_hdr)
    out.extend(sect_hdrs)
    out.extend(b"\x00" * (headers_raw - len(out)))
    for s in pe_sects:
        out.extend(s["data"])
        out.extend(b"\x00" * (s["raw_sz"] - len(s["data"])))

    open(out_path, "wb").write(out)
    print(f"Wrote PE32+ {out_path} ({len(out)} B, entry=0x{entry_rva:x}, imports={sum(len(v) for v in imports_by_dll.values())} funcs from {dll_list})")

if __name__ == "__main__":
    build_pe64(sys.argv[1], sys.argv[2])
