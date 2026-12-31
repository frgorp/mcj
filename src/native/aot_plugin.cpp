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
    const size_t local_count = prog.classes.size();
    std::unordered_set<std::string> names;
    for (const auto& c : prog.classes) names.insert(c.name);
    std::vector<std::string> packages;
    for (const auto& path : opts.plugin_hosts) {
        bool root = layers.empty();
        auto& layer = layers.emplace_back();
        if (!read_file_string(path, layer.contents)) {
            err = "cannot read plugin host ABI: " + path;
            return false;
        }
        err = "malformed or incompatible plugin host ABI: " + path;
        std::istringstream in(layer.contents);
        std::string magic, rt_hash, gc, parent;
        int32_t bound;
        if (!(in >> magic >> rt_hash >> gc >> bound >> parent) || rt_hash != hex64(runtime_hash) ||
            gc != opts.gc_mode) return false;
        if (root) {
            if (magic != "MCJHOST2" || bound <= AotContext::first_user_cid) return false;
            limit = bound;
            hash = fingerprint(layer.contents);
        } else if (magic != "MCJDSO2" || bound || parent != fingerprint(layers[layers.size()-2].contents)) {
            err = "plugin ancestor ABI mismatch (pass --plugin-host in parent-first order): " + path;
            return false;
        }
        layer.begin = prog.classes.size();
        layer.prefix = magic + " " + rt_hash + " " + gc + " " + std::to_string(bound) + " " + parent + "\n";
        ParsedClass* c = nullptr;
        std::string symbol;
        char tag;
        uint32_t offset;
        while (in >> tag) {
            if (tag == 'P' && root && !c) {
                if (!(in >> std::quoted(packages.emplace_back()))) return false;
                layer.prefix += "P \"" + packages.back() + "\"\n";
            } else if (tag == 'C') {
                c = &prog.classes.emplace_back();
                int32_t id;
                if (!(in >> std::quoted(c->name) >> std::quoted(c->super_name) >> c->access_flags >> id >> offset >> symbol) ||
                    c->name.empty() || (root ? (id < AotContext::first_user_cid || id >= limit) : id != 0)) return false;
                if (!names.insert(c->name).second) {
                    err = "plugin shadows ancestor class: " + c->name;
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
        layer.end = prog.classes.size();
        if (layer.begin == layer.end) return false;
    }
    if (!packages.empty()) {
        auto allowed = [&](const std::string& name) {
            auto found = host_ids.find(name);
            if (found == host_ids.end() || !found->second) return true;
            for (const auto& p : packages) if (name.starts_with(p + "/")) return true;
            err = "plugin cannot extend sealed host type " + name + " (use --open-pkg)";
            return false;
        };
        for (size_t i = 0; i < local_count; ++i) {
            const auto& c = prog.classes[i];
            if (!allowed(c.super_name)) return false;
            for (const auto& name : c.interfaces) if (!allowed(name)) return false;
        }
    }
    err.clear();
    return true;
}

static void write_class(std::ostream& out, const ParsedClass& c, int32_t id,
                        const AotContext& ctx, const LlvmLayoutTable& lay) {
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

bool AotPluginAbi::prepare(const AotOptions& opts, uint64_t runtime_hash, const AotContext& ctx,
                           const LlvmLayoutTable& lay, std::string& err) {
    // Validate all parent layouts against this target, not just the direct
    // superclass. The declarations are ordered as in the original classfile.
    const auto& classes = ctx.program().classes;
    for (const auto& layer : layers) {
        std::ostringstream replay;
        replay << layer.prefix;
        for (size_t i = layer.begin; i < layer.end; ++i)
            write_class(replay, classes[i], host_ids.at(classes[i].name), ctx, lay);
        if (layer.contents != replay.view()) {
            err = "imported host layouts or exported symbols differ from manifest";
            return false;
        }
    }
    // Each DSO exports only its own declarations. The parent digest ties a
    // layer to the complete chain without copying the root manifest per JAR.
    std::ostringstream out;
    if (opts.allow_plugins) {
        limit = ctx.class_id_limit();
        uint64_t code = fnv1a_64(ctx.program().main_class);
        for (const auto& c : classes) {
            for (const auto& entry : c.cp) {
                code = fnv1a_64(entry.utf8, code);
                code = fnv1a_64(&entry.raw_bits, sizeof(entry.raw_bits), code);
                code = fnv1a_64(&entry.int_val, sizeof(entry.int_val), code);
            }
            for (const auto& m : c.methods) code = fnv1a_64(m.code.bytecode.data(), m.code.bytecode.size(), code);
        }
        out << "MCJHOST2 " << hex64(runtime_hash) << ' ' << opts.gc_mode << ' ' << limit << ' ' << hex64(code) << '\n';
        for (const auto& p : opts.open_packages) out << "P " << std::quoted(p) << '\n';
    } else {
        out << "MCJDSO2 " << hex64(runtime_hash) << ' ' << opts.gc_mode << " 0 " << fingerprint(layers.back().contents) << '\n';
    }
    const size_t count = layers.empty() ? classes.size() : layers.front().begin;
    for (size_t i = 0; i < count; ++i)
        write_class(out, classes[i], opts.allow_plugins ? ctx.user_cid(classes[i].name) : 0, ctx, lay);
    manifest = out.str();
    if (opts.allow_plugins) hash = fingerprint(manifest);
    return true;
}

void AotPluginAbi::emit(LlvmTuEmitter& em, const AotOptions& opts) const {
    auto getter = [&](const char* fn, const std::string& value) {
        em.body() << "define ptr @" << fn << "() { ret ptr " << em.intern_cstr(value) << " }\n";
    };
    if (opts.allow_plugins) {
        getter("mcj_host_abi", hash);
        getter("mcj_host_toolchain", toolchain);
        getter("mcj_host_clang", clang_path);
        getter("mcj_host_ld", linker_path);
        em.body() << "define i32 @mcj_host_mask() { ret i32 " << opts.opt_flags.mask() << " }\n";
        getter("mcj_host_manifest", fs::absolute(opts.host_manifest).string());
        getter("mcj_host_compiler", fs::read_symlink("/proc/self/exe").string());
        em.body() << "define i32 @mcj_host_class_limit() { ret i32 " << limit << " }\n";
    } else getter("mcj_plugin_abi", hash);
}

} // namespace mcj
