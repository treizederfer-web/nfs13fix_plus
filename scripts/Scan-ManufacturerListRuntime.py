# IDAPython 9.x - scan LIVE NFS13.exe code for VehicleList/ManufacturerList field accesses.
#
# IMPORTANT:
#   1. Open the PC NFS13.exe IDB in IDA.
#   2. Launch NFS13.exe normally and attach IDA's debugger to the running process.
#   3. Suspend the process in IDA before running this script.
#   4. Run this script using File -> Script file.
#
# Why this script exists:
#   The on-disk/IDB .text bytes at known game functions are encrypted/encoded.
#   ida_bytes.get_bytes() therefore sees non-instruction data. The live process
#   has the executable code after the game's runtime unpack/decrypt stage.
#   This script reads that process memory through ida_idd.dbg_read_memory().
#
# Read-only: this script does not write process memory or patch the IDB.
#
# Output:
#   D:\EA\mw2012-research\addon_cars\mw2012_manufacturer_runtime_xrefs.txt

import os
import struct
import ida_dbg
import ida_idd
import ida_segment
import ida_bytes
import ida_funcs
import idautils
import idc
import idaapi

TARGETS = {
    0x2100: "VehicleList.manufacturer_array",
    0x2104: "VehicleList.manufacturer_count",
    0x2108: "VehicleList.mapping_count",
    0x210C: "VehicleList.descriptor_count",
}
CHUNK_SIZE = 0x10000
MAX_RESULTS_PER_FIELD = 250
KNOWN_CODE_EAS = (0x68B7C0, 0x683170, 0x6835C0, 0x42B930, 0x5988B0)


def hx(data):
    if data is None:
        return "<unreadable>"
    return " ".join("%02X" % b for b in bytearray(data))


def get_debug_memory_ranges():
    try:
        ranges = ida_idd.dbg_get_memory_info()
    except Exception as exc:
        print("[!] dbg_get_memory_info failed: %s" % exc)
        return []
    if not ranges:
        return []
    result = []
    for item in ranges:
        try:
            start, end, name, sclass, sbase, bitness, perm = item
            result.append({
                "start": int(start),
                "end": int(end),
                "name": str(name),
                "sclass": str(sclass),
                "sbase": int(sbase),
                "bitness": int(bitness),
                "perm": int(perm),
            })
        except Exception:
            result.append({"raw": repr(item)})
    return result


def choose_text_range(mem_ranges, idb_text):
    if not idb_text:
        return None, 0

    idb_start = idb_text.start_ea
    idb_end = idb_text.end_ea
    idb_size = idb_end - idb_start
    idb_name = idc.get_segm_name(idb_start).lower()

    scored = []
    for r in mem_ranges:
        if "start" not in r:
            continue
        start = r["start"]
        end = r["end"]
        size = end - start
        label = (r["name"] + " " + r["sclass"]).lower()
        score = 0
        if idb_name and idb_name in label:
            score += 100
        if ".text" in label or "code" in label:
            score += 50
        if size == idb_size:
            score += 100
        elif size >= idb_size * 0.90 and size <= idb_size * 1.10:
            score += 40
        if r["perm"] & ida_segment.SEGPERM_EXEC:
            score += 20
        if score:
            scored.append((score, r))

    if scored:
        scored.sort(key=lambda x: x[0], reverse=True)
        chosen = scored[0][1]
        delta = chosen["start"] - idb_start
        return chosen, delta

    # Most IDA local debugging sessions rebase the IDB to the loaded image.
    # Fall back to the IDB .text address only after verifying it is readable.
    try:
        probe = ida_idd.dbg_read_memory(idb_start, 16)
    except Exception:
        probe = None
    if probe:
        return {
            "start": idb_start,
            "end": idb_end,
            "name": idb_name + " (address fallback)",
            "sclass": "CODE",
            "perm": ida_segment.SEGPERM_EXEC,
        }, 0
    return None, 0


def is_modrm_candidate(data, disp_pos):
    # For 32-bit x86 disp32 memory operands:
    #   [ModRM][disp32]       if r/m != 4
    #   [ModRM][SIB][disp32]  if r/m == 4
    # This rejects most raw data/immediate occurrences before collecting context.
    if disp_pos >= 1:
        modrm = data[disp_pos - 1]
        if (modrm >> 6) == 2 and (modrm & 7) != 4:
            return True, disp_pos - 1, "modrm"
    if disp_pos >= 2:
        modrm = data[disp_pos - 2]
        sib = data[disp_pos - 1]
        if (modrm >> 6) == 2 and (modrm & 7) == 4:
            return True, disp_pos - 2, "modrm+sib:%02X" % sib
    return False, None, ""


def get_function_name(runtime_ea, delta):
    idb_ea = runtime_ea - delta
    try:
        fn = ida_funcs.get_func(idb_ea)
        if fn:
            return "%s (IDB 0x%08X)" % (idc.get_func_name(idb_ea), idb_ea)
    except Exception:
        pass
    return "<no IDB function mapping at 0x%08X>" % idb_ea


def scan_text(runtime_start, runtime_end, delta):
    results = {disp: [] for disp in TARGETS}
    raw_counts = {disp: 0 for disp in TARGETS}
    candidate_counts = {disp: 0 for disp in TARGETS}
    seen_hits = {disp: set() for disp in TARGETS}
    total_size = runtime_end - runtime_start
    print("[*] Scanning live executable range 0x%08X-0x%08X (%u bytes)" %
          (runtime_start, runtime_end, total_size))

    offset = 0
    while offset < total_size:
        # Read three extra bytes so a disp32 split at a chunk boundary is visible.
        owned_size = min(CHUNK_SIZE, total_size - offset)
        read_size = min(CHUNK_SIZE + 3, total_size - offset)
        read_start = runtime_start + offset
        try:
            blob = ida_idd.dbg_read_memory(read_start, read_size)
        except Exception as exc:
            print("[!] Read failed at 0x%08X: %s" % (read_start, exc))
            offset += read_size
            continue

        if not blob:
            print("[!] No bytes returned at 0x%08X (size=0x%X)" %
                  (read_start, read_size))
            offset += read_size
            continue

        data = bytes(blob)
        for disp, label in TARGETS.items():
            needle = struct.pack("<I", disp)
            pos = 0
            while True:
                pos = data.find(needle, pos)
                if pos < 0 or pos >= owned_size:
                    break
                runtime_ea = read_start + pos
                if runtime_ea not in seen_hits[disp]:
                    seen_hits[disp].add(runtime_ea)
                    raw_counts[disp] += 1
                    valid, insn_guess, form = is_modrm_candidate(data, pos)
                    if valid:
                        candidate_counts[disp] += 1
                        # Context lets us decode the exact instruction later,
                        # without confusing encrypted bytes from the IDB with live code.
                        left = max(0, pos - 12)
                        right = min(len(data), pos + 12)
                        context = data[left:right]
                        context_ea = read_start + left
                        row = {
                            "runtime_ea": runtime_ea,
                            "guess_ea": read_start + insn_guess,
                            "context_ea": context_ea,
                            "context": hx(context),
                            "form": form,
                            "function": get_function_name(runtime_ea, delta),
                        }
                        if len(results[disp]) < MAX_RESULTS_PER_FIELD:
                            results[disp].append(row)
                pos += 1

        # Advance by the non-overlapping chunk size; the three extra bytes above
        # cover a four-byte target crossing the boundary without duplicate hits.
        offset += min(CHUNK_SIZE, total_size - offset)

    return raw_counts, candidate_counts, results


def main():
    state = ida_dbg.get_process_state()
    debugger_name = ida_idd.dbg_get_name()
    print("[*] Debugger=%r process_state=%s" %
          (debugger_name, state))

    if not debugger_name or state == ida_dbg.DSTATE_NOTASK:
        print("[STOP] No process is attached. Attach IDA to the running NFS13.exe first.")
        return
    if state != ida_dbg.DSTATE_SUSP:
        print("[STOP] NFS13.exe must be suspended before reading a consistent code snapshot.")
        print("       In IDA: Debugger -> Suspend process, then run this script again.")
        return

    idb_text = None
    for seg_ea in idautils.Segments():
        seg = ida_segment.getseg(seg_ea)
        if not seg:
            continue
        if (seg.perm & ida_segment.SEGPERM_EXEC) and idc.get_segm_name(seg.start_ea).lower() == ".text":
            idb_text = seg
            break
    if not idb_text:
        print("[STOP] Could not locate the IDB .text segment.")
        return

    idb_start = idb_text.start_ea
    idb_end = idb_text.end_ea
    idb_size = idb_end - idb_start

    mem_ranges = get_debug_memory_ranges()
    print("[*] Debug memory map:")
    for r in mem_ranges:
        print("    %s" % repr(r))

    chosen, delta = choose_text_range(mem_ranges, idb_text)
    if not chosen:
        print("[STOP] Could not map IDB .text to live process memory.")
        print("       Send the memory-map lines above; do not use static get_bytes for this scan.")
        return

    runtime_start = chosen["start"]
    runtime_end = chosen["end"]
    if runtime_end - runtime_start > idb_size * 1.15:
        runtime_end = runtime_start + idb_size
    print("[*] IDB .text=0x%08X-0x%08X size=0x%X" %
          (idb_start, idb_end, idb_size))
    print("[*] Runtime .text=0x%08X-0x%08X delta=0x%X name=%s" %
          (runtime_start, runtime_end, delta, chosen["name"]))

    # Confirm the key difference: static IDB bytes versus live code bytes.
    print("[*] Static/live byte comparison at known code locations:")
    for idb_ea in KNOWN_CODE_EAS:
        runtime_ea = idb_ea + delta
        static = ida_bytes.get_bytes(idb_ea, 16)
        live = ida_idd.dbg_read_memory(runtime_ea, 16)
        print("    0x%08X runtime=0x%08X" % (idb_ea, runtime_ea))
        print("        IDB : %s" % hx(static))
        print("        LIVE: %s" % hx(live))

    raw_counts, candidate_counts, results = scan_text(runtime_start, runtime_end, delta)
    lines = [
        "MW2012 live ManufacturerList / VehicleList field reference scan",
        "Input: %s" % idc.get_input_file_path(),
        "Debugger: %s" % debugger_name,
        "Process state: %s" % state,
        "IDB image base: 0x%X" % idaapi.get_imagebase(),
        "IDB .text: 0x%08X-0x%08X" % (idb_start, idb_end),
        "Runtime .text: 0x%08X-0x%08X" % (runtime_start, runtime_end),
        "Runtime delta: 0x%X" % delta,
        "",
    ]

    for disp, label in TARGETS.items():
        lines.append("%s (disp=0x%04X): raw=%u modrm_candidates=%u" %
                     (label, disp, raw_counts[disp], candidate_counts[disp]))
        for row in results[disp]:
            lines.append("    runtime=0x%08X guess=0x%08X context@0x%08X form=%s" %
                         (row["runtime_ea"], row["guess_ea"],
                          row["context_ea"], row["form"]))
            lines.append("        function=%s" % row["function"])
            lines.append("        bytes=%s" % row["context"])
        lines.append("")

    report = "\n".join(lines)
    print("\n" + report)
    out_dir = r"D:\EA\mw2012-research\addon_cars"
    if not os.path.isdir(out_dir):
        out_dir = os.path.dirname(idc.get_input_file_path())
    out_path = os.path.join(out_dir, "mw2012_manufacturer_runtime_xrefs.txt")
    try:
        with open(out_path, "w") as f:
            f.write(report)
        print("[+] Report saved: %s" % out_path)
    except Exception as exc:
        print("[!] Could not save report: %s" % exc)


main()
