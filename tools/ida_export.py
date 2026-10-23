# IDA headless export: functions, code heads, switch tables, names, imports
import json, idaapi, idautils, idc, ida_funcs, ida_nalt, ida_auto, ida_bytes, ida_segment, ida_name, ida_pro, ida_xref, ida_ua
ida_auto.auto_wait()
out = {"funcs": [], "switches": {}, "names": {}, "imports": {}, "segments": [], "code_heads": []}
for s in idautils.Segments():
    seg = ida_segment.getseg(s)
    out["segments"].append({"start": seg.start_ea, "end": seg.end_ea, "name": ida_segment.get_segm_name(seg), "perm": seg.perm})
for fea in idautils.Functions():
    f = ida_funcs.get_func(fea)
    chunks = [(a, b) for a, b in idautils.Chunks(fea)]
    out["funcs"].append({"start": fea, "end": f.end_ea, "name": idc.get_func_name(fea), "flags": f.flags,
                         "chunks": chunks, "frsize": f.frsize, "argsize": f.argsize})
for ea in idautils.Heads():
    if ida_bytes.is_code(ida_bytes.get_flags(ea)):
        out["code_heads"].append(ea)
        si = ida_nalt.get_switch_info(ea)
        if si:
            res = idaapi.calc_switch_cases(ea, si)
            targets = sorted(set(res.targets)) if res else []
            out["switches"][ea] = {"targets": targets, "jumps": si.jumps, "ncases": si.ncases, "elbase": si.elbase}
for ea, n in idautils.Names():
    out["names"][ea] = n
def imp_cb(ea, name, ordinal):
    out["imports"][ea] = [cur_mod, name if name else "#%d" % ordinal]
    return True
for i in range(ida_nalt.get_import_module_qty()):
    cur_mod = ida_nalt.get_import_module_name(i)
    ida_nalt.enum_import_names(i, imp_cb)
with open(idc.ARGV[1], "w") as fp:
    json.dump(out, fp)
ida_pro.qexit(0)
