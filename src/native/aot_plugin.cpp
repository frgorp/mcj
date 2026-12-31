#include "native/aot_plugin.h"
#include "common/util.h"

#include <filesystem>
#include <iomanip>
#include <sstream>

namespace mcj {
namespace fs = std::filesystem;

// The fingerprint is a compatibility check, not an authenticity check. Both
// the host manifest and the compiler/cache must be trusted like the executable.
static std::string fingerprint(const std::string& manifest) {
    return hex64(fnv1a_64(manifest)) + hex64(fnv1a_64(manifest, 0x9e3779b97f4a7c15ULL));
}

bool AotPluginAbi::import_host(const AotOptions& opts, uint64_t runtime_hash,
                               AotProgram& prog, std::string& err) {
    if (!read_file_string(opts.plugin_host, manifest)) {
        err = "cannot read plugin host ABI: " + opts.plugin_host;
        return false;
    }
    err = "malformed or incompatible plugin host ABI: " + opts.plugin_host;
    std::istringstream in(manifest);
    std::string magic, rt_hash, gc;
    if (!(in >> magic >> rt_hash >> gc >> limit) || magic != "MCJHOST1" ||
        rt_hash != hex64(runtime_hash) || gc != opts.gc_mode || limit <= AotContext::first_user_cid) return false;
    std::unordered_set<std::string> names;
    for (const auto& c : prog.classes) names.insert(c.name);
    ParsedClass* c = nullptr;
    std::string symbol;
    char tag;
    uint32_t offset;
    while (in >> tag) {
        if (tag == 'C') {
            c = &prog.classes.emplace_back();
            int32_t id;
            if (!(in >> std::quoted(c->name) >> std::quoted(c->super_name) >> c->access_flags >> id >> offset >> symbol) ||
                c->name.empty() || id < AotContext::first_user_cid || id >= limit) return false;
            if (!names.insert(c->name).second) {
                err = "plugin shadows host class: " + c->name;
                return false;
            }
            host_ids.emplace(c->name, id);
        } else if (c && tag == 'I') {
            if (!(in >> std::quoted(c->interfaces.emplace_back()))) return false;
        } else if (c && tag == 'F') {
            auto& f = c->fields.emplace_back();
            if (!(in >> std::quoted(f.name) >> std::quoted(f.descriptor) >> f.access_flags >> offset)) return false;
        } else if (c && tag == 'M') {
            auto& m = c->methods.emplace_back();
            if (!(in >> std::quoted(m.name) >> std::quoted(m.descriptor) >> m.access_flags >> symbol)) return false;
            // No bytecode: an exported symbol is a definition for resolution only.
            m.has_code = symbol != "-";
        } else return false;
    }
    if (host_ids.empty()) return false;
    err.clear();
    return true;
}

bool AotPluginAbi::prepare(const AotOptions& opts, uint64_t runtime_hash, const AotContext& ctx,
                           const LlvmLayoutTable& lay, std::string& err) {
    if (opts.allow_plugins) limit = ctx.class_id_limit();
    std::ostringstream out;
    out << "MCJHOST1 " << hex64(runtime_hash) << ' ' << opts.gc_mode << ' ' << limit << '\n';
    // Preserve declaration order (required to replay the layout, including GC
    // reference offsets). Sort by manifest order, not the plugin's topo order.
    for (const auto& c : ctx.program().classes) {
        if (!opts.allow_plugins && !host_ids.count(c.name)) continue;
        int32_t id = opts.allow_plugins ? ctx.user_cid(c.name) : host_ids.at(c.name);
        out << "C " << std::quoted(c.name) << ' ' << std::quoted(c.super_name) << ' ' << c.access_flags
            << ' ' << id << ' ' << lay.find_class_layout(c.name)->total_size << ' ' << aot_ci_name(c.name) << '\n';
        for (const auto& i : c.interfaces) out << "I " << std::quoted(i) << '\n';
        for (const auto& f : c.fields) {
            uint32_t offset = (f.access_flags & ACC_STATIC) ? 0 : lay.field_offset(c.name, f.name, f.descriptor);
            out << "F " << std::quoted(f.name) << ' ' << std::quoted(f.descriptor) << ' ' << f.access_flags
                << ' ' << offset << '\n';
        }
        for (const auto& m : c.methods) {
            out << "M " << std::quoted(m.name) << ' ' << std::quoted(m.descriptor) << ' ' << m.access_flags << ' '
                << (ctx.is_method_compiled(c, m) ? aot_fn_name(c.name, m.name, m.descriptor) : "-") << '\n';
        }
    }
    if (opts.allow_plugins) manifest = out.str();
    else if (manifest != out.str()) {
        err = "imported host layouts or exported symbols differ from manifest";
        return false;
    }
    hash = fingerprint(manifest);
    return true;
}

void AotPluginAbi::emit(LlvmTuEmitter& em, const AotOptions& opts) const {
    auto getter = [&](const char* fn, const std::string& value) {
        em.body() << "define ptr @" << fn << "() { ret ptr " << em.intern_cstr(value) << " }\n";
    };
    if (opts.allow_plugins) {
        getter("mcj_host_abi", hash);
        getter("mcj_host_manifest", fs::absolute(opts.host_manifest).string());
        getter("mcj_host_compiler", fs::read_symlink("/proc/self/exe").string());
        em.body() << "define i32 @mcj_host_class_limit() { ret i32 " << limit << " }\n";
    } else getter("mcj_plugin_abi", hash);
}

} // namespace mcj
