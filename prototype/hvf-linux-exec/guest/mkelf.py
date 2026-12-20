#!/usr/bin/env python3
"""
Minimal ELF64 (ET_REL -> ET_EXEC) static linker for x86-64 Linux guest objects
compiled with Apple CLT `clang -target x86_64-unknown-linux-elf -c`.

Produces a standard, statically linked 64-bit x86-64 Linux ELF executable with:
  - PT_LOAD[0] (PF_R | PF_X) at 0x400000: ELF header, program headers, .text*, .rodata*
  - PT_LOAD[1] (PF_R | PF_W) at next page: .data*, .bss*
"""
import struct
import sys

ELF_MAGIC = b"\x7fELF"
ET_REL = 1
ET_EXEC = 2
EM_X86_64 = 62

SHT_PROGBITS = 1
SHT_SYMTAB = 2
SHT_RELA = 4
SHT_NOBITS = 8

SHF_WRITE = 0x1
SHF_ALLOC = 0x2
SHF_EXECINSTR = 0x4

PT_LOAD = 1
PF_X = 1
PF_W = 2
PF_R = 4

R_X86_64_NONE = 0
R_X86_64_64 = 1
R_X86_64_PC32 = 2
R_X86_64_PLT32 = 4
R_X86_64_32 = 10
R_X86_64_32S = 11

PAGE_SIZE = 0x1000
BASE_VADDR = 0x400000


def align_up(val, align):
    if align <= 1:
        return val
    return (val + align - 1) & ~(align - 1)


def read_cstr(buf, off):
    end = buf.index(b"\x00", off)
    return buf[off:end].decode("utf-8", errors="replace")


def link_elf(obj_path, out_path, entry_name="_start"):
    data = open(obj_path, "rb").read()
    if data[:4] != ELF_MAGIC or data[4] != 2 or data[5] != 1:
        raise RuntimeError(f"{obj_path}: not a 64-bit little-endian ELF file")

    (
        e_type,
        e_machine,
        _e_version,
        _e_entry,
        _e_phoff,
        e_shoff,
        _e_flags,
        _e_ehsize,
        _e_phentsize,
        _e_phnum,
        e_shentsize,
        e_shnum,
        e_shstrndx,
    ) = struct.unpack_from("<HHIQQQIHHHHHH", data, 16)

    if e_type != ET_REL or e_machine != EM_X86_64:
        raise RuntimeError(f"{obj_path}: expected ET_REL EM_X86_64, got type={e_type} mach={e_machine}")

    sections = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        fields = struct.unpack_from("<IIQQQQIIQQ", data, off)
        sections.append(
            {
                "idx": i,
                "sh_name": fields[0],
                "sh_type": fields[1],
                "sh_flags": fields[2],
                "sh_addr": fields[3],
                "sh_offset": fields[4],
                "sh_size": fields[5],
                "sh_link": fields[6],
                "sh_info": fields[7],
                "sh_addralign": fields[8],
                "sh_entsize": fields[9],
            }
        )

    shstr = sections[e_shstrndx]
    shstr_bytes = data[shstr["sh_offset"] : shstr["sh_offset"] + shstr["sh_size"]]
    for s in sections:
        s["name"] = read_cstr(shstr_bytes, s["sh_name"])

    # Partition SHF_ALLOC sections into RX (.text*, .rodata*) and RW (.data*, .bss*)
    rx_secs = []
    rw_prog_secs = []
    rw_bss_secs = []
    for s in sections:
        if not (s["sh_flags"] & SHF_ALLOC) or s["sh_size"] == 0:
            continue
        if s["sh_type"] == SHT_NOBITS:
            rw_bss_secs.append(s)
        elif s["sh_flags"] & SHF_WRITE:
            rw_prog_secs.append(s)
        else:
            rx_secs.append(s)

    # Put .text.start first so entry is at start of code
    rx_secs.sort(key=lambda s: (0 if s["name"] == ".text.start" else (1 if s["name"].startswith(".text") else 2), s["idx"]))

    ehdr_size = 64
    phdr_size = 56
    phnum = 2 if (rw_prog_secs or rw_bss_secs) else 1
    headers_end = ehdr_size + phnum * phdr_size

    sec_vaddr = {}
    rx_buf = bytearray(headers_end)
    for s in rx_secs:
        al = max(1, s["sh_addralign"])
        pos = align_up(len(rx_buf), al)
        rx_buf.extend(b"\x00" * (pos - len(rx_buf)))
        sec_vaddr[s["idx"]] = BASE_VADDR + pos
        rx_buf.extend(data[s["sh_offset"] : s["sh_offset"] + s["sh_size"]])

    rx_filesz = len(rx_buf)
    rx_memsz = rx_filesz

    # Place RW segment on the next page boundary
    rw_file_off = align_up(rx_filesz, PAGE_SIZE)
    rw_vaddr = BASE_VADDR + rw_file_off
    rw_buf = bytearray()
    for s in rw_prog_secs:
        al = max(1, s["sh_addralign"])
        pos = align_up(len(rw_buf), al)
        rw_buf.extend(b"\x00" * (pos - len(rw_buf)))
        sec_vaddr[s["idx"]] = rw_vaddr + pos
        rw_buf.extend(data[s["sh_offset"] : s["sh_offset"] + s["sh_size"]])

    rw_filesz = len(rw_buf)
    rw_memsz = rw_filesz
    for s in rw_bss_secs:
        al = max(1, s["sh_addralign"])
        pos = align_up(rw_memsz, al)
        sec_vaddr[s["idx"]] = rw_vaddr + pos
        rw_memsz = pos + s["sh_size"]

    # Parse symbol table
    symtabs = [s for s in sections if s["sh_type"] == SHT_SYMTAB]
    if len(symtabs) != 1:
        raise RuntimeError(f"expected 1 SHT_SYMTAB, found {len(symtabs)}")
    symtab = symtabs[0]
    strtab = sections[symtab["sh_link"]]
    str_bytes = data[strtab["sh_offset"] : strtab["sh_offset"] + strtab["sh_size"]]

    syms = []
    num_syms = symtab["sh_size"] // symtab["sh_entsize"]
    for i in range(num_syms):
        off = symtab["sh_offset"] + i * symtab["sh_entsize"]
        st_name, st_info, st_other, st_shndx, st_value, st_size = struct.unpack_from("<IBBHQQ", data, off)
        name = read_cstr(str_bytes, st_name)
        addr = None
        if st_shndx in sec_vaddr:
            addr = sec_vaddr[st_shndx] + st_value
        elif st_shndx == 0xFFF1:  # SHN_ABS
            addr = st_value
        syms.append({"name": name, "shndx": st_shndx, "value": st_value, "addr": addr})

    entry_vaddr = None
    for sym in syms:
        if sym["name"] == entry_name and sym["addr"] is not None:
            entry_vaddr = sym["addr"]
            break
    if entry_vaddr is None:
        raise RuntimeError(f"entry symbol {entry_name!r} not found")

    # Apply RELA relocations
    def patch_bytes(vaddr, raw):
        if BASE_VADDR <= vaddr < BASE_VADDR + len(rx_buf):
            off = vaddr - BASE_VADDR
            rx_buf[off : off + len(raw)] = raw
        elif rw_vaddr <= vaddr < rw_vaddr + len(rw_buf):
            off = vaddr - rw_vaddr
            rw_buf[off : off + len(raw)] = raw
        else:
            raise RuntimeError(f"relocation target {vaddr:#x} outside file-backed segments")

    for s in sections:
        if s["sh_type"] != SHT_RELA:
            continue
        target_idx = s["sh_info"]
        if target_idx not in sec_vaddr:
            continue
        target_base = sec_vaddr[target_idx]
        nrel = s["sh_size"] // s["sh_entsize"]
        for i in range(nrel):
            off = s["sh_offset"] + i * s["sh_entsize"]
            r_offset, r_info, r_addend = struct.unpack_from("<QQq", data, off)
            r_sym = r_info >> 32
            r_type = r_info & 0xFFFFFFFF
            sym = syms[r_sym]
            if sym["addr"] is None:
                raise RuntimeError(f"undefined symbol {sym['name']!r} in {s['name']}")
            S = sym["addr"]
            P = target_base + r_offset
            A = r_addend
            if r_type == R_X86_64_NONE:
                continue
            elif r_type == R_X86_64_64:
                patch_bytes(P, struct.pack("<Q", (S + A) & 0xFFFFFFFFFFFFFFFF))
            elif r_type in (R_X86_64_PC32, R_X86_64_PLT32):
                val = S + A - P
                patch_bytes(P, struct.pack("<i", val))
            elif r_type == R_X86_64_32:
                patch_bytes(P, struct.pack("<I", S + A))
            elif r_type == R_X86_64_32S:
                patch_bytes(P, struct.pack("<i", S + A))
            else:
                raise RuntimeError(f"unsupported relocation type {r_type} for {sym['name']!r}")

    # Build ELF64 header
    e_ident = struct.pack("<4sBBBBB7s", ELF_MAGIC, 2, 1, 1, 0, 0, b"\x00" * 7)
    ehdr = e_ident + struct.pack(
        "<HHIQQQIHHHHHH",
        ET_EXEC,
        EM_X86_64,
        1,
        entry_vaddr,
        ehdr_size,
        0,  # e_shoff
        0,  # e_flags
        ehdr_size,
        phdr_size,
        phnum,
        0,
        0,
        0,
    )

    phdrs = bytearray()
    # PT_LOAD[0]: RX
    phdrs.extend(
        struct.pack(
            "<IIQQQQQQ",
            PT_LOAD,
            PF_R | PF_X,
            0,
            BASE_VADDR,
            BASE_VADDR,
            rx_filesz,
            rx_memsz,
            PAGE_SIZE,
        )
    )
    if phnum == 2:
        phdrs.extend(
            struct.pack(
                "<IIQQQQQQ",
                PT_LOAD,
                PF_R | PF_W,
                rw_file_off,
                rw_vaddr,
                rw_vaddr,
                rw_filesz,
                rw_memsz,
                PAGE_SIZE,
            )
        )

    rx_buf[0:ehdr_size] = ehdr
    rx_buf[ehdr_size : ehdr_size + len(phdrs)] = phdrs

    out = bytearray(rx_buf)
    if phnum == 2:
        out.extend(b"\x00" * (rw_file_off - len(out)))
        out.extend(rw_buf)

    with open(out_path, "wb") as f:
        f.write(out)

    print(
        f"Linked {out_path}: entry={entry_vaddr:#x} "
        f"RX={BASE_VADDR:#x}+{rx_memsz:#x} "
        + (f"RW={rw_vaddr:#x}+{rw_memsz:#x} (filesz={rw_filesz:#x})" if phnum == 2 else "")
    )


if __name__ == "__main__":
    if len(sys.argv) != 3:
        print(f"usage: {sys.argv[0]} <in.o> <out.elf>", file=sys.stderr)
        sys.exit(2)
    link_elf(sys.argv[1], sys.argv[2])
