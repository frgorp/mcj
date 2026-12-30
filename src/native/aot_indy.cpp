#include "native/aot_indy.h"
#include "java/sema.h"

namespace mcj {

namespace {

uint16_t rd_u2(const std::vector<uint8_t>& bc, size_t pc) {
    return (uint16_t(bc[pc]) << 8) | bc[pc + 1];
}

bool decode_indy(const ParsedClass& cls, uint16_t cp_idx,
                 uint16_t& bsm_idx, std::string& name, std::string& desc) {
    if (cp_idx == 0 || cp_idx >= cls.cp.size()) return false;
    const auto& e = cls.cp[cp_idx];
    if (e.tag != 18) return false;
    bsm_idx = e.idx1;
    uint16_t nt_idx = e.idx2;
    if (nt_idx == 0 || nt_idx >= cls.cp.size() || cls.cp[nt_idx].tag != 12) return false;
    name = cls.cp_utf8(cls.cp[nt_idx].idx1);
    desc = cls.cp_utf8(cls.cp[nt_idx].idx2);
    return bsm_idx < cls.bootstrap_methods.size();
}

bool decode_method_handle(const ParsedClass& cls, uint16_t idx,
                          uint8_t& ref_kind, std::string& owner, std::string& name, std::string& desc) {
    if (idx == 0 || idx >= cls.cp.size() || cls.cp[idx].tag != 15) return false;
    ref_kind = cls.cp[idx].ref_kind;
    cls.cp_member(cls.cp[idx].idx1, owner, name, desc);
    return !owner.empty() && !name.empty();
}

std::string decode_method_type(const ParsedClass& cls, uint16_t idx) {
    if (idx == 0 || idx >= cls.cp.size() || cls.cp[idx].tag != 16) return "";
    return cls.cp_utf8(cls.cp[idx].idx1);
}

std::string site_key(const std::string& owner, const std::string& mname, const std::string& mdesc, size_t pc) {
    return owner + "#" + mname + "#" + mdesc + "@" + std::to_string(pc);
}

std::string desc_to_internal_type(const std::string& desc) {
    if (desc.size() >= 2 && desc.front() == 'L' && desc.back() == ';') {
        return desc.substr(1, desc.size() - 2);
    }
    return desc;
}

} // namespace

void aot_discover_indy_sites(AotContext& ctx) {
    for (const auto* c : ctx.topo_order()) {
        for (const auto& m : c->methods) {
            if (!ctx.is_method_compiled(*c, m)) continue;
            const auto& bc = m.code.bytecode;
            for (size_t pc = 0; pc < bc.size(); ) {
                size_t len = aot_jvm_insn_len(bc, pc);
                if (len == 0 || pc + len > bc.size()) break;
                if (bc[pc] == 0xBA && pc + 5 <= bc.size()) {
                    uint16_t cp_idx = rd_u2(bc, pc + 1);
                    uint16_t bsm_idx = 0;
                    std::string inv_name, inv_desc;
                    if (decode_indy(*c, cp_idx, bsm_idx, inv_name, inv_desc)) {
                        const auto& bm = c->bootstrap_methods[bsm_idx];
                        if (bm.owner == "java/lang/invoke/LambdaMetafactory" &&
                            (bm.name == "metafactory" || bm.name == "altMetafactory") &&
                            bm.args.size() >= 3) {
                            IndyLambdaClass lam;
                            lam.id = static_cast<int32_t>(ctx.indy_lambdas().size());
                            lam.cls_id = ctx.next_cid();
                            lam.owner_class = c->name;
                            lam.synthetic_name = c->name + "$$McjLambda$" + std::to_string(lam.id);
                            lam.cap_descs = parse_method_param_descs(inv_desc);
                            lam.iface_internal = desc_to_internal_type(parse_method_return_desc(inv_desc));
                            lam.sam_name = inv_name;
                            lam.sam_desc = decode_method_type(*c, bm.args[0]);
                            decode_method_handle(*c, bm.args[1], lam.impl_ref_kind,
                                                 lam.impl_owner, lam.impl_name, lam.impl_desc);
                            lam.instantiated_desc = decode_method_type(*c, bm.args[2]);
                            if (lam.instantiated_desc.empty()) lam.instantiated_desc = lam.sam_desc;

                            if (bm.name == "altMetafactory" && bm.args.size() >= 4) {
                                int32_t flags = (bm.args[3] < c->cp.size()) ? c->cp[bm.args[3]].int_val : 0;
                                size_t pos = 4;
                                if (flags & 1) { // FLAG_SERIALIZABLE
                                    lam.extra_ifaces.push_back("java/io/Serializable");
                                }
                                if ((flags & 2) && pos < bm.args.size()) { // FLAG_MARKERS
                                    int32_t nm = (bm.args[pos] < c->cp.size()) ? c->cp[bm.args[pos]].int_val : 0;
                                    ++pos;
                                    for (int32_t k = 0; k < nm && pos < bm.args.size(); ++k, ++pos) {
                                        std::string mi = c->cp_class(bm.args[pos]);
                                        if (!mi.empty()) lam.extra_ifaces.push_back(mi);
                                    }
                                }
                                if ((flags & 4) && pos < bm.args.size()) { // FLAG_BRIDGES
                                    int32_t nb = (bm.args[pos] < c->cp.size()) ? c->cp[bm.args[pos]].int_val : 0;
                                    ++pos;
                                    for (int32_t k = 0; k < nb && pos < bm.args.size(); ++k, ++pos) {
                                        std::string bd = decode_method_type(*c, bm.args[pos]);
                                        if (!bd.empty() && bd != lam.sam_desc) {
                                            lam.bridges.push_back({lam.sam_name, bd});
                                        }
                                    }
                                }
                            }

                            ctx.indy_site_map()[site_key(c->name, m.name, m.descriptor, pc)] = lam.id;
                            ctx.indy_lambdas().push_back(std::move(lam));
                        }
                    }
                }
                pc += len;
            }
        }
    }
}

} // namespace mcj
