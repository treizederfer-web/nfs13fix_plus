# IDAPython 9.3 - scan VehicleList ManufacturerList field references.
# Run from IDA with the MW2012 PC NFS13.exe IDB open.
# Read-only: this script does not patch code or process memory.
#
# Output: D:\EA\mw2012-research\addon_cars\mw2012_manufacturer_field_xrefs.txt
#
# The runtime probe established:
#   VehicleList +0x2100 = ManufacturerList pointer
#   VehicleList +0x2104 = ManufacturerList count
#   VehicleList +0x2108 = VehicleList mapping count
#   VehicleList +0x210C = descriptor count
# It also established that VehicleListEntry +0x14 (ManufacturerId) equals
# the first DWORD in the matching ManufacturerList record. The record stride
# appears to be 0x14 and is being verified by reference analysis.

import os
import struct
import idaapi
import ida_bytes
import ida_ua
import ida_segment
import ida_funcs
import idautils
import idc

TARGETS = {
    0x2100: "VehicleList.manufacturer_array",
    0x2104: "VehicleList.manufacturer_count",
    0x2108: "VehicleList.mapping_count",
    0x210C: "VehicleList.descriptor_count",
}
MAX_BACK = 12
MAX_PER_FIELD = 500


def get_segments():
    for seg_ea in idautils.Segments():
        seg = ida_segment.getseg(seg_ea)
        if seg and (seg.perm & ida_segment.SEGPERM_EXEC):
            yield seg


def operand_disp(op):
    if op.type in (ida_ua.o_displ, ida_ua.o_mem):
        return int(op.addr) & 0xFFFFFFFF
    return None


def scan():
    found = {}
    for seg in get_segments():
        size = seg.end_ea - seg.start_ea
        blob = ida_bytes.get_bytes(seg.start_ea, size)
        if not blob:
            print("[!] Could not read segment %s" % ida_segment.get_segm_name(seg))
            continue

        print("[*] Scanning %s: %08X-%08X (%d bytes)" % (
            ida_segment.get_segm_name(seg), seg.start_ea, seg.end_ea, size))

        for disp, label in TARGETS.items():
            needle = struct.pack("<I", disp)
            pos = 0
            raw_hits = 0
            while True:
                pos = blob.find(needle, pos)
                if pos < 0:
                    break
                raw_hits += 1
                disp_ea = seg.start_ea + pos

                for back in range(1, MAX_BACK + 1):
                    ea = disp_ea - back
                    if ea < seg.start_ea:
                        continue
                    insn = ida_ua.insn_t()
                    insn_size = ida_ua.decode_insn(insn, ea)
                    if not insn_size or ea + insn_size != disp_ea + 4:
                        continue

                    matched_ops = []
                    for op_idx, op in enumerate(insn.ops):
                        if op.type == ida_ua.o_void:
                            break
                        if operand_disp(op) == disp:
                            matched_ops.append(op_idx)
                    if not matched_ops:
                        continue

                    key = (ea, disp)
                    if key in found:
                        continue
                    disasm = idc.generate_disasm_line(ea, 0) or idc.GetDisasm(ea)
                    fn = ida_funcs.get_func(ea)
                    fn_name = idc.get_func_name(ea) if fn else "<no function boundary>"
                    found[key] = {
                        "ea": ea,
                        "disp": disp,
                        "label": label,
                        "disasm": disasm,
                        "function": fn_name,
                        "operand_indices": ",".join(str(x) for x in matched_ops),
                        "bytes": ida_bytes.get_bytes(ea, insn_size).hex(" "),
                    }
                    if sum(1 for x in found.values() if x["disp"] == disp) >= MAX_PER_FIELD:
                        break
                if sum(1 for x in found.values() if x["disp"] == disp) >= MAX_PER_FIELD:
                    break
                pos += 1

            print("    %s: %d raw occurrence(s), %d decoded candidate(s)" % (
                label, raw_hits,
                sum(1 for x in found.values() if x["disp"] == disp)))

    return sorted(found.values(), key=lambda x: (x["disp"], x["ea"]))


results = scan()
lines = [
    "MW2012 ManufacturerList / VehicleList field reference scan",
    "Input: %s" % idc.get_input_file_path(),
    "Image base: 0x%X" % idaapi.get_imagebase(),
    "Candidate instruction references: %d" % len(results),
    "",
]
for item in results:
    lines.append("0x%08X  disp=0x%04X  ops=%s  %s" % (
        item["ea"], item["disp"], item["operand_indices"], item["label"]))
    lines.append("    %s" % item["disasm"])
    lines.append("    function=%s bytes=%s" % (item["function"], item["bytes"]))

report = "\n".join(lines)
print("\n" + report)
out_dir = r"D:\EA\mw2012-research\addon_cars"
if not os.path.isdir(out_dir):
    out_dir = os.path.dirname(idc.get_input_file_path())
out_path = os.path.join(out_dir, "mw2012_manufacturer_field_xrefs.txt")
try:
    with open(out_path, "w") as f:
        f.write(report)
    print("\n[+] Report saved: %s" % out_path)
except Exception as exc:
    print("\n[!] Could not save report: %s" % exc)
