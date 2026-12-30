#include "android/maven_resolver.h"
#include "common/util.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <queue>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace fs = std::filesystem;

namespace mcj {

namespace {

std::string trim_ws(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string group_to_path(const std::string& g) {
    std::string out = g;
    for (char& c : out) if (c == '.') c = '/';
    return out;
}

bool parse_coord(const std::string& spec, std::string& g, std::string& a, std::string& v) {
    auto parts = split_string(trim_ws(spec), ':');
    if (parts.size() < 2) return false;
    g = parts[0];
    a = parts[1];
    v = (parts.size() >= 3) ? parts[2] : "";
    return !g.empty() && !a.empty();
}

std::string normalize_version_range(const std::string& raw) {
    std::string s = trim_ws(raw);
    if (s.empty()) return "";
    // Handle exact bracketed range "[1.7.4]" or "[1.7.4,2.0)" -> pick concrete bound
    if (s.front() == '[' || s.front() == '(') {
        std::string inner = s.substr(1);
        if (!inner.empty() && (inner.back() == ']' || inner.back() == ')')) inner.pop_back();
        auto comma = inner.find(',');
        if (comma != std::string::npos) {
            std::string lo = trim_ws(inner.substr(0, comma));
            std::string hi = trim_ws(inner.substr(comma + 1));
            return !lo.empty() ? lo : hi;
        }
        return trim_ws(inner);
    }
    return s;
}

// ---------- Minimal Recursive-Descent JSON Parser (for Gradle .module metadata) ----------

struct JsonVal {
    enum Type { Null, Bool, Num, Str, Arr, Obj } type = Null;
    bool b = false;
    std::string s;
    std::vector<JsonVal> arr;
    std::unordered_map<std::string, JsonVal> obj;

    const JsonVal* get(const std::string& k) const {
        if (type != Obj) return nullptr;
        auto it = obj.find(k);
        return (it == obj.end()) ? nullptr : &it->second;
    }
    std::string get_str(const std::string& k, const std::string& def = "") const {
        const JsonVal* v = get(k);
        return (v && v->type == Str) ? v->s : def;
    }
};

class JsonParser {
public:
    explicit JsonParser(const std::string& src) : s_(src) {}
    bool parse(JsonVal& out) {
        skip_ws();
        return parse_val(out);
    }
private:
    const std::string& s_;
    size_t p_ = 0;

    void skip_ws() {
        while (p_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[p_]))) ++p_;
    }
    bool parse_str(std::string& out) {
        if (p_ >= s_.size() || s_[p_] != '"') return false;
        ++p_;
        out.clear();
        while (p_ < s_.size()) {
            char c = s_[p_++];
            if (c == '"') return true;
            if (c == '\\' && p_ < s_.size()) {
                char e = s_[p_++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u':
                        if (p_ + 4 <= s_.size()) {
                            unsigned code = 0;
                            for (int i = 0; i < 4; ++i) {
                                char h = s_[p_++];
                                code <<= 4;
                                if (h >= '0' && h <= '9') code |= (h - '0');
                                else if (h >= 'a' && h <= 'f') code |= (h - 'a' + 10);
                                else if (h >= 'A' && h <= 'F') code |= (h - 'A' + 10);
                            }
                            if (code < 0x80) out.push_back(char(code));
                            else out.push_back('?');
                        }
                        break;
                    default: out.push_back(e); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }
    bool parse_val(JsonVal& v) {
        skip_ws();
        if (p_ >= s_.size()) return false;
        char c = s_[p_];
        if (c == '"') {
            v.type = JsonVal::Str;
            return parse_str(v.s);
        }
        if (c == '{') {
            v.type = JsonVal::Obj;
            ++p_;
            skip_ws();
            if (p_ < s_.size() && s_[p_] == '}') { ++p_; return true; }
            while (p_ < s_.size()) {
                skip_ws();
                std::string key;
                if (!parse_str(key)) return false;
                skip_ws();
                if (p_ >= s_.size() || s_[p_] != ':') return false;
                ++p_;
                JsonVal val;
                if (!parse_val(val)) return false;
                v.obj[std::move(key)] = std::move(val);
                skip_ws();
                if (p_ < s_.size() && s_[p_] == ',') { ++p_; continue; }
                if (p_ < s_.size() && s_[p_] == '}') { ++p_; return true; }
                return false;
            }
            return false;
        }
        if (c == '[') {
            v.type = JsonVal::Arr;
            ++p_;
            skip_ws();
            if (p_ < s_.size() && s_[p_] == ']') { ++p_; return true; }
            while (p_ < s_.size()) {
                JsonVal elem;
                if (!parse_val(elem)) return false;
                v.arr.push_back(std::move(elem));
                skip_ws();
                if (p_ < s_.size() && s_[p_] == ',') { ++p_; continue; }
                if (p_ < s_.size() && s_[p_] == ']') { ++p_; return true; }
                return false;
            }
            return false;
        }
        if (s_.compare(p_, 4, "true") == 0) { p_ += 4; v.type = JsonVal::Bool; v.b = true; return true; }
        if (s_.compare(p_, 5, "false") == 0) { p_ += 5; v.type = JsonVal::Bool; v.b = false; return true; }
        if (s_.compare(p_, 4, "null") == 0) { p_ += 4; v.type = JsonVal::Null; return true; }
        // Number
        size_t st = p_;
        while (p_ < s_.size() && (std::isdigit(static_cast<unsigned char>(s_[p_])) ||
               s_[p_] == '-' || s_[p_] == '+' || s_[p_] == '.' || s_[p_] == 'e' || s_[p_] == 'E')) {
            ++p_;
        }
        if (p_ == st) return false;
        v.type = JsonVal::Num;
        v.s = s_.substr(st, p_ - st);
        return true;
    }
};

// ---------- Lightweight XML Helpers (for Maven .pom files) ----------

std::string strip_xml_comments(const std::string& xml) {
    std::string out;
    out.reserve(xml.size());
    size_t i = 0;
    while (i < xml.size()) {
        auto pos = xml.find("<!--", i);
        if (pos == std::string::npos) { out.append(xml, i); break; }
        out.append(xml, i, pos - i);
        auto end = xml.find("-->", pos + 4);
        if (end == std::string::npos) break;
        i = end + 3;
    }
    return out;
}

// Extract direct/nested first tag text inside `xml`
std::string xml_tag_text(const std::string& xml, const std::string& tag) {
    std::string open = "<" + tag;
    std::string close = "</" + tag + ">";
    size_t pos = 0;
    while ((pos = xml.find(open, pos)) != std::string::npos) {
        size_t after = pos + open.size();
        if (after < xml.size() && (xml[after] == '>' || std::isspace(static_cast<unsigned char>(xml[after])))) {
            size_t gt = xml.find('>', after);
            if (gt == std::string::npos) return "";
            if (gt > after && xml[gt - 1] == '/') return ""; // self-closing
            size_t end = xml.find(close, gt + 1);
            if (end == std::string::npos) return "";
            return trim_ws(xml.substr(gt + 1, end - (gt + 1)));
        }
        pos = after;
    }
    return "";
}

std::vector<std::string> xml_all_blocks(const std::string& xml, const std::string& tag) {
    std::vector<std::string> out;
    std::string open = "<" + tag;
    std::string close = "</" + tag + ">";
    size_t pos = 0;
    while ((pos = xml.find(open, pos)) != std::string::npos) {
        size_t after = pos + open.size();
        if (after < xml.size() && (xml[after] == '>' || std::isspace(static_cast<unsigned char>(xml[after])))) {
            size_t gt = xml.find('>', after);
            if (gt == std::string::npos) break;
            if (gt > after && xml[gt - 1] == '/') { pos = gt + 1; continue; }
            size_t end = xml.find(close, gt + 1);
            if (end == std::string::npos) break;
            out.push_back(xml.substr(gt + 1, end - (gt + 1)));
            pos = end + close.size();
        } else {
            pos = after;
        }
    }
    return out;
}

std::string xml_remove_block(const std::string& xml, const std::string& tag) {
    std::string out = xml;
    std::string open = "<" + tag;
    std::string close = "</" + tag + ">";
    size_t pos = 0;
    while ((pos = out.find(open, pos)) != std::string::npos) {
        size_t after = pos + open.size();
        if (after < out.size() && (out[after] == '>' || std::isspace(static_cast<unsigned char>(out[after])))) {
            size_t gt = out.find('>', after);
            if (gt == std::string::npos) break;
            size_t end = out.find(close, gt + 1);
            if (end == std::string::npos) break;
            out.erase(pos, (end + close.size()) - pos);
        } else {
            pos = after;
        }
    }
    return out;
}

std::string substitute_pom_props(const std::string& val, const std::unordered_map<std::string, std::string>& props) {
    std::string res = val;
    for (int pass = 0; pass < 4; ++pass) {
        size_t st = res.find("${");
        if (st == std::string::npos) break;
        bool changed = false;
        std::string next;
        size_t i = 0;
        while (i < res.size()) {
            size_t p = res.find("${", i);
            if (p == std::string::npos) { next.append(res, i); break; }
            size_t q = res.find('}', p + 2);
            if (q == std::string::npos) { next.append(res, i); break; }
            next.append(res, i, p - i);
            std::string key = res.substr(p + 2, q - (p + 2));
            auto it = props.find(key);
            if (it != props.end()) {
                next += it->second;
                changed = true;
            } else {
                next.append(res, p, q - p + 1);
            }
            i = q + 1;
        }
        res = std::move(next);
        if (!changed) break;
    }
    return res;
}

// ---------- Cached Artifact Metadata (POM / Module) ----------

struct DepEdge {
    std::string group;
    std::string artifact;
    std::string version; // may be empty -> resolved via BOM/constraints
    std::unordered_set<std::string> exclusions; // "group:artifact" or "group:*"
};

struct ArtifactMeta {
    bool valid = false;
    std::string packaging = "jar"; // "jar", "aar", "pom", "bundle"
    std::string explicit_filename; // from .module files[0].name (Gradle local cache filename)
    std::string explicit_url;      // from .module files[0].url (remote Maven repository filename)
    std::string redirect_group;
    std::string redirect_artifact;
    std::string redirect_version;
    std::vector<DepEdge> deps;
    std::unordered_map<std::string, std::string> constraints; // group:artifact -> ver
    std::vector<std::tuple<std::string, std::string, std::string>> imported_boms;
};

// In-memory 404 memoization per process
std::mutex g_net_mu;
std::unordered_set<std::string> g_missing_files;

std::string find_in_gradle_cache(
    const std::string& group,
    const std::string& artifact,
    const std::string& version,
    const std::string& filename) {
    fs::path base = fs::path(get_home_dir()) / ".gradle/caches/modules-2/files-2.1" / group / artifact / version;
    std::error_code ec;
    if (!fs::is_directory(base, ec)) return "";
    for (const auto& hdir : fs::directory_iterator(base, ec)) {
        if (!hdir.is_directory()) continue;
        fs::path cand = hdir.path() / filename;
        if (fs::is_regular_file(cand, ec)) return cand.string();
    }
    return "";
}

int score_module_variant(const JsonVal& var, bool prefer_android, bool for_bom) {
    std::string name = var.get_str("name");
    const JsonVal* attrs = var.get("attributes");
    std::string usage = attrs ? attrs->get_str("org.gradle.usage") : "";
    std::string cat = attrs ? attrs->get_str("org.gradle.category") : "";
    std::string kt_plat = attrs ? attrs->get_str("org.jetbrains.kotlin.platform.type") : "";
    std::string agp_type = attrs ? attrs->get_str("com.android.build.api.attributes.BuildTypeAttr") : "";
    std::string art_type = attrs ? attrs->get_str("artifactType") : "";

    if (cat == "documentation" || name.find("Sources") != std::string::npos ||
        name.find("Javadoc") != std::string::npos || name.find("sources") != std::string::npos ||
        name.find("javadoc") != std::string::npos) {
        return -1000;
    }
    if (name.find("testFixtures") != std::string::npos || name.find("TestFixtures") != std::string::npos) {
        return -1000;
    }
    if (for_bom) {
        if (cat == "platform" || cat == "enforced-platform" ||
            name.find("Runtime") != std::string::npos || name.find("Api") != std::string::npos) {
            return 100;
        }
        return 10;
    }

    if (cat == "platform" || cat == "enforced-platform") return -500;
    if (!kt_plat.empty() && kt_plat != "androidJvm" && kt_plat != "jvm" && kt_plat != "common") {
        return -1000; // reject js, wasm, native, ios, macos, etc.
    }
    if (name.find("Metadata") != std::string::npos || name.find("metadata") != std::string::npos) {
        return -800;
    }
    if (usage == "kotlin-metadata" || usage == "kotlin-api" || usage == "kotlin-runtime") {
        if (kt_plat == "common" || kt_plat.empty()) return -800;
    }
    if (name.find("Debug") != std::string::npos || agp_type == "debug") {
        // prefer release variants of libraries over debug variants
        return -20;
    }

    int score = 0;
    if (usage == "java-runtime") score += 100;
    else if (usage == "java-api") score += 60;
    else if (usage.empty()) score += 20;

    if (prefer_android) {
        if (kt_plat == "androidJvm" || name.find("android") != std::string::npos || name.find("Android") != std::string::npos) {
            score += 50;
        } else if (kt_plat == "jvm" || name.find("jvm") != std::string::npos || name.find("Jvm") != std::string::npos) {
            score += 30;
        }
    } else {
        if (kt_plat == "jvm" || name.find("jvm") != std::string::npos || name.find("Jvm") != std::string::npos) {
            score += 50;
        } else if (kt_plat == "androidJvm") {
            score += 30;
        }
    }

    if (agp_type == "release" || name.find("Release") != std::string::npos || name.find("release") != std::string::npos) {
        score += 15;
    }
    if (var.get("files") && !var.get("files")->arr.empty()) score += 25;
    if (var.get("available-at")) score += 20;
    if (art_type == "aar" || art_type == "jar") score += 5;
    return score;
}

bool parse_gradle_module(
    const std::string& json_text,
    bool prefer_android,
    bool for_bom,
    ArtifactMeta& out) {
    JsonVal root;
    JsonParser jp(json_text);
    if (!jp.parse(root) || root.type != JsonVal::Obj) return false;
    const JsonVal* vars = root.get("variants");
    if (!vars || vars->type != JsonVal::Arr || vars->arr.empty()) return false;

    if (for_bom) {
        out.valid = true;
        out.packaging = "pom";
        for (const auto& var : vars->arr) {
            if (const JsonVal* dcs = var.get("dependencyConstraints")) {
                for (const auto& dc : dcs->arr) {
                    std::string g = dc.get_str("group");
                    std::string m = dc.get_str("module");
                    std::string v;
                    if (const JsonVal* vo = dc.get("version")) {
                        v = vo->get_str("requires");
                        if (v.empty()) v = vo->get_str("strictly");
                        if (v.empty()) v = vo->get_str("prefers");
                    }
                    v = normalize_version_range(v);
                    if (!g.empty() && !m.empty() && !v.empty()) {
                        out.constraints[g + ":" + m] = v;
                    }
                }
            }
        }
        return true;
    }

    int best_score = -9999;
    const JsonVal* best_var = nullptr;
    for (const auto& var : vars->arr) {
        int sc = score_module_variant(var, prefer_android, false);
        if (sc > best_score) {
            best_score = sc;
            best_var = &var;
        }
    }
    if (!best_var || best_score < 0) return false;

    out.valid = true;

    // Check available-at redirect (e.g. androidx.compose.ui:ui -> ui-android)
    if (const JsonVal* avail = best_var->get("available-at")) {
        out.redirect_group = avail->get_str("group");
        out.redirect_artifact = avail->get_str("module");
        out.redirect_version = avail->get_str("version");
        out.packaging = "pom";
    }

    // Check explicit files
    if (const JsonVal* files = best_var->get("files")) {
        for (const auto& f : files->arr) {
            std::string fn = f.get_str("name");
            std::string fu = f.get_str("url");
            if (ends_with(fn, ".aar") || ends_with(fu, ".aar")) {
                out.explicit_filename = fn;
                out.explicit_url = fu;
                out.packaging = "aar";
                break;
            }
            if ((ends_with(fn, ".jar") || ends_with(fu, ".jar")) && out.explicit_filename.empty()) {
                out.explicit_filename = fn;
                out.explicit_url = fu;
                out.packaging = "jar";
            }
        }
    } else if (out.redirect_artifact.empty()) {
        // Variant with no files and no available-at -> pure POM / aggregator
        out.packaging = "pom";
    }

    // Collect dependencyConstraints from chosen variant
    if (const JsonVal* dcs = best_var->get("dependencyConstraints")) {
        for (const auto& dc : dcs->arr) {
            std::string g = dc.get_str("group");
            std::string m = dc.get_str("module");
            std::string v;
            if (const JsonVal* vo = dc.get("version")) {
                v = vo->get_str("requires");
                if (v.empty()) v = vo->get_str("strictly");
                if (v.empty()) v = vo->get_str("prefers");
            }
            v = normalize_version_range(v);
            if (!g.empty() && !m.empty() && !v.empty()) {
                out.constraints[g + ":" + m] = v;
            }
        }
    }

    // Collect dependencies
    if (const JsonVal* deps = best_var->get("dependencies")) {
        for (const auto& d : deps->arr) {
            std::string g = d.get_str("group");
            std::string m = d.get_str("module");
            if (g.empty() || m.empty()) continue;

            // Check if this dependency is a BOM platform import
            bool is_platform = false;
            if (const JsonVal* da = d.get("attributes")) {
                std::string dc = da->get_str("org.gradle.category");
                if (dc == "platform" || dc == "enforced-platform") is_platform = true;
            }

            std::string v;
            if (const JsonVal* vo = d.get("version")) {
                v = vo->get_str("requires");
                if (v.empty()) v = vo->get_str("strictly");
                if (v.empty()) v = vo->get_str("prefers");
            }
            v = normalize_version_range(v);

            if (is_platform) {
                if (!v.empty()) out.imported_boms.push_back({g, m, v});
                continue;
            }

            DepEdge edge;
            edge.group = g;
            edge.artifact = m;
            edge.version = v;
            if (const JsonVal* exs = d.get("excludes")) {
                for (const auto& ex : exs->arr) {
                    std::string eg = ex.get_str("group", "*");
                    std::string em = ex.get_str("module", "*");
                    edge.exclusions.insert(eg + ":" + em);
                }
            }
            out.deps.push_back(std::move(edge));
        }
    }

    return true;
}

void parse_maven_pom_recursive(
    const std::string& group,
    const std::string& artifact,
    const std::string& version,
    const std::vector<std::string>& repo_urls,
    bool offline,
    int depth,
    std::unordered_map<std::string, std::string>& props,
    ArtifactMeta& out) {
    if (depth > 8) return;
    std::string pom_path = fetch_maven_file(group, artifact, version, artifact + "-" + version + ".pom", repo_urls, offline);
    if (pom_path.empty()) return;

    std::string raw_xml;
    if (!read_file_string(pom_path, raw_xml)) return;
    std::string xml = strip_xml_comments(raw_xml);

    // Parent POM first so child overrides properties & dependencies
    std::string parent_blk = xml_tag_text(xml, "parent");
    if (!parent_blk.empty()) {
        std::string pg = xml_tag_text(parent_blk, "groupId");
        std::string pa = xml_tag_text(parent_blk, "artifactId");
        std::string pv = xml_tag_text(parent_blk, "version");
        if (!pg.empty()) props["project.parent.groupId"] = pg;
        if (!pv.empty()) props["project.parent.version"] = pv;
        if (!pg.empty() && !pa.empty() && !pv.empty()) {
            ArtifactMeta parent_meta;
            parse_maven_pom_recursive(pg, pa, pv, repo_urls, offline, depth + 1, props, parent_meta);
            for (const auto& kv : parent_meta.constraints) {
                out.constraints.emplace(kv.first, kv.second);
            }
            for (const auto& b : parent_meta.imported_boms) {
                out.imported_boms.push_back(b);
            }
        }
    }

    props["project.groupId"] = group;
    props["pom.groupId"] = group;
    props["project.artifactId"] = artifact;
    props["project.version"] = version;
    props["pom.version"] = version;

    // Parse <properties>
    std::string prop_blk = xml_tag_text(xml, "properties");
    if (!prop_blk.empty()) {
        size_t i = 0;
        while (i < prop_blk.size()) {
            size_t lt = prop_blk.find('<', i);
            if (lt == std::string::npos) break;
            size_t gt = prop_blk.find('>', lt + 1);
            if (gt == std::string::npos) break;
            if (lt + 1 < prop_blk.size() && (prop_blk[lt + 1] == '/' || prop_blk[lt + 1] == '!')) {
                i = gt + 1;
                continue;
            }
            std::string tag = trim_ws(prop_blk.substr(lt + 1, gt - (lt + 1)));
            auto sp = tag.find(' ');
            if (sp != std::string::npos) tag = tag.substr(0, sp);
            if (gt > lt && prop_blk[gt - 1] == '/') { i = gt + 1; continue; }
            std::string close = "</" + tag + ">";
            size_t end = prop_blk.find(close, gt + 1);
            if (end == std::string::npos) { i = gt + 1; continue; }
            props[tag] = trim_ws(prop_blk.substr(gt + 1, end - (gt + 1)));
            i = end + close.size();
        }
    }

    if (depth == 0) {
        out.valid = true;
        std::string xml_no_parent = xml_remove_block(xml, "parent");
        std::string xml_top = xml_remove_block(xml_remove_block(xml_no_parent, "dependencyManagement"), "dependencies");
        std::string pkg = xml_tag_text(xml_top, "packaging");
        if (!pkg.empty()) {
            out.packaging = (pkg == "bundle") ? "jar" : pkg;
        }
    }

    // Parse <dependencyManagement>
    std::string dm_blk = xml_tag_text(xml, "dependencyManagement");
    if (!dm_blk.empty()) {
        for (const auto& db : xml_all_blocks(dm_blk, "dependency")) {
            std::string dg = substitute_pom_props(xml_tag_text(db, "groupId"), props);
            std::string da = substitute_pom_props(xml_tag_text(db, "artifactId"), props);
            std::string dv = normalize_version_range(substitute_pom_props(xml_tag_text(db, "version"), props));
            std::string dscope = xml_tag_text(db, "scope");
            std::string dtype = xml_tag_text(db, "type");
            if (dg.empty() || da.empty() || dv.empty()) continue;
            if (dscope == "import" && dtype == "pom") {
                out.imported_boms.push_back({dg, da, dv});
            } else {
                out.constraints[dg + ":" + da] = dv;
            }
        }
    }

    // Parse direct <dependencies> (only at depth == 0)
    if (depth == 0) {
        std::string xml_no_dm = xml_remove_block(xml, "dependencyManagement");
        std::string deps_blk = xml_tag_text(xml_no_dm, "dependencies");
        for (const auto& db : xml_all_blocks(deps_blk, "dependency")) {
            std::string scope = xml_tag_text(db, "scope");
            std::string opt = xml_tag_text(db, "optional");
            std::string classifier = xml_tag_text(db, "classifier");
            if (scope == "test" || scope == "provided" || scope == "system") continue;
            if (opt == "true") continue;
            if (!classifier.empty() && classifier != "android") continue;

            std::string dg = substitute_pom_props(xml_tag_text(db, "groupId"), props);
            std::string da = substitute_pom_props(xml_tag_text(db, "artifactId"), props);
            std::string dv = normalize_version_range(substitute_pom_props(xml_tag_text(db, "version"), props));
            if (dg.empty() || da.empty()) continue;

            DepEdge edge;
            edge.group = dg;
            edge.artifact = da;
            edge.version = dv;
            for (const auto& exb : xml_all_blocks(db, "exclusion")) {
                std::string eg = xml_tag_text(exb, "groupId");
                std::string em = xml_tag_text(exb, "artifactId");
                if (!eg.empty() && !em.empty()) edge.exclusions.insert(eg + ":" + em);
            }
            out.deps.push_back(std::move(edge));
        }
    }
}

bool is_excluded(const std::string& g, const std::string& a, const std::unordered_set<std::string>& ex) {
    if (ex.empty()) return false;
    return ex.count(g + ":" + a) || ex.count(g + ":*") || ex.count("*:" + a) || ex.count("*:*");
}

} // namespace

std::string get_maven_cache_dir() {
    std::string dir = get_cache_dir() + "/maven";
    std::error_code ec;
    fs::create_directories(dir, ec);
    return dir;
}

int compare_maven_versions(const std::string& a, const std::string& b) {
    if (a == b) return 0;
    auto split_ver = [](const std::string& s) {
        std::vector<std::string> toks;
        std::string cur;
        for (char c : s) {
            if (c == '.' || c == '-' || c == '_') {
                if (!cur.empty()) { toks.push_back(cur); cur.clear(); }
            } else {
                cur.push_back(c);
            }
        }
        if (!cur.empty()) toks.push_back(cur);
        return toks;
    };
    auto ta = split_ver(a);
    auto tb = split_ver(b);
    size_t n = std::max(ta.size(), tb.size());
    auto is_num = [](const std::string& s) {
        if (s.empty()) return false;
        for (char c : s) if (!std::isdigit(static_cast<unsigned char>(c))) return false;
        return true;
    };
    auto qual_rank = [](const std::string& s) -> int {
        std::string l = s;
        for (char& c : l) c = char(std::tolower(static_cast<unsigned char>(c)));
        if (l.find("alpha") != std::string::npos) return -40;
        if (l.find("beta") != std::string::npos) return -30;
        if (l.find("rc") != std::string::npos) return -20;
        if (l.find("snapshot") != std::string::npos) return -50;
        if (l == "android") return 5;
        return 0;
    };
    for (size_t i = 0; i < n; ++i) {
        if (i >= ta.size()) {
            // 1.0 > 1.0-alpha01, 1.0 < 1.0.1
            return is_num(tb[i]) ? -1 : (qual_rank(tb[i]) < 0 ? 1 : -1);
        }
        if (i >= tb.size()) {
            return is_num(ta[i]) ? 1 : (qual_rank(ta[i]) < 0 ? -1 : 1);
        }
        bool na = is_num(ta[i]), nb = is_num(tb[i]);
        if (na && nb) {
            long long va = std::strtoll(ta[i].c_str(), nullptr, 10);
            long long vb = std::strtoll(tb[i].c_str(), nullptr, 10);
            if (va != vb) return va < vb ? -1 : 1;
        } else if (na != nb) {
            return na ? 1 : -1;
        } else {
            int ra = qual_rank(ta[i]), rb = qual_rank(tb[i]);
            if (ra != rb) return ra < rb ? -1 : 1;
            if (ta[i] != tb[i]) return ta[i] < tb[i] ? -1 : 1;
        }
    }
    return 0;
}

std::string fetch_maven_file(
    const std::string& group,
    const std::string& artifact,
    const std::string& version,
    const std::string& filename,
    const std::vector<std::string>& repo_urls,
    bool offline) {
    if (group.empty() || artifact.empty() || version.empty() || filename.empty()) return "";

    std::string rel = group_to_path(group) + "/" + artifact + "/" + version + "/" + filename;
    fs::path local_path = fs::path(get_maven_cache_dir()) / rel;
    std::error_code ec;
    if (fs::is_regular_file(local_path, ec) && fs::file_size(local_path, ec) > 0) {
        return local_path.string();
    }

    // Read-only fallback to existing ~/.gradle/caches/modules-2/files-2.1
    std::string gradle_hit = find_in_gradle_cache(group, artifact, version, filename);
    if (!gradle_hit.empty()) return gradle_hit;

    if (offline) return "";

    {
        std::lock_guard<std::mutex> lk(g_net_mu);
        if (g_missing_files.count(rel)) return "";
    }

    // Check negative cache marker for optional .module files
    fs::path miss_marker = fs::path(local_path.string() + ".404");
    if (ends_with(filename, ".module") && fs::is_regular_file(miss_marker, ec)) {
        std::lock_guard<std::mutex> lk(g_net_mu);
        g_missing_files.insert(rel);
        return "";
    }

    fs::create_directories(local_path.parent_path(), ec);
    std::string tmp_path = local_path.string() + ".tmp." + std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id()));

    for (const auto& base_url : repo_urls) {
        std::string url = base_url;
        if (!url.empty() && url.back() == '/') url.pop_back();
        url += "/" + rel;

        std::string cmd = "curl -fsSL --connect-timeout 15 --max-time 60 -o \"" + tmp_path + "\" \"" + url + "\" 2>/dev/null";
        int rc = std::system(cmd.c_str());
        if (rc == 0 && fs::is_regular_file(tmp_path, ec) && fs::file_size(tmp_path, ec) > 0) {
            fs::rename(tmp_path, local_path, ec);
            if (!ec) return local_path.string();
            // Concurrent download race: check if destination now exists
            fs::remove(tmp_path, ec);
            if (fs::is_regular_file(local_path, ec)) return local_path.string();
        } else {
            fs::remove(tmp_path, ec);
        }
    }

    if (ends_with(filename, ".module")) {
        write_file_bytes(miss_marker.string(), reinterpret_cast<const uint8_t*>("0"), 1);
    }
    {
        std::lock_guard<std::mutex> lk(g_net_mu);
        g_missing_files.insert(rel);
    }
    return "";
}

bool resolve_maven_dependencies(
    const MavenResolveOptions& opts,
    std::vector<ResolvedArtifact>& out_artifacts,
    std::string& err_out) {
    out_artifacts.clear();
    std::error_code ec;

    // 1. Fast <1ms lockfile cache check!
    if (!opts.lock_file.empty() && !opts.lock_key.empty() && fs::is_regular_file(opts.lock_file, ec)) {
        std::ifstream in(opts.lock_file);
        std::string hdr;
        if (std::getline(in, hdr) && hdr == ("#KEY=" + opts.lock_key)) {
            std::vector<ResolvedArtifact> cached;
            bool all_ok = true;
            std::string line;
            while (std::getline(in, line)) {
                if (line.empty()) continue;
                auto cols = split_string(line, '\t');
                if (cols.size() != 5) { all_ok = false; break; }
                if (!fs::is_regular_file(cols[4], ec)) { all_ok = false; break; }
                cached.push_back({cols[0], cols[1], cols[2], cols[3], cols[4]});
            }
            if (all_ok && !cached.empty()) {
                out_artifacts = std::move(cached);
                return true;
            }
        }
    }

    std::vector<std::string> repos = opts.repo_urls;
    if (repos.empty()) {
        repos = {"https://dl.google.com/dl/android/maven2", "https://repo1.maven.org/maven2"};
    }

    if (opts.progress) {
        std::cout << "==> Resolving Maven dependencies (" << opts.artifacts.size()
                  << " direct, " << opts.boms.size() << " BOMs)..." << std::endl;
    }

    // 2. Resolve BOM constraints recursively (both .module and .pom!)
    std::unordered_map<std::string, std::string> bom_versions;
    std::unordered_set<std::string> visited_boms;
    std::queue<std::tuple<std::string, std::string, std::string>> bom_q;

    for (const auto& b : opts.boms) {
        std::string g, a, v;
        if (parse_coord(b, g, a, v) && !v.empty()) {
            bom_q.push({g, a, v});
        }
    }

    auto process_bom = [&](const std::string& g, const std::string& a, const std::string& v) {
        std::string key = g + ":" + a + ":" + v;
        if (!visited_boms.insert(key).second) return;

        // Check .module first
        std::string mod_p = fetch_maven_file(g, a, v, a + "-" + v + ".module", repos, opts.offline);
        if (!mod_p.empty()) {
            std::string txt;
            if (read_file_string(mod_p, txt)) {
                ArtifactMeta m;
                if (parse_gradle_module(txt, opts.prefer_android, true, m)) {
                    for (const auto& kv : m.constraints) {
                        auto it = bom_versions.find(kv.first);
                        if (it == bom_versions.end() || compare_maven_versions(kv.second, it->second) > 0) {
                            bom_versions[kv.first] = kv.second;
                        }
                    }
                }
            }
        }
        // Also check .pom (some BOMs only declare dependencyManagement / import in .pom)
        std::unordered_map<std::string, std::string> props;
        ArtifactMeta pm;
        parse_maven_pom_recursive(g, a, v, repos, opts.offline, 0, props, pm);
        for (const auto& kv : pm.constraints) {
            auto it = bom_versions.find(kv.first);
            if (it == bom_versions.end() || compare_maven_versions(kv.second, it->second) > 0) {
                bom_versions[kv.first] = kv.second;
            }
        }
        for (const auto& imp : pm.imported_boms) {
            bom_q.push(imp);
        }
    };

    while (!bom_q.empty()) {
        auto [g, a, v] = bom_q.front();
        bom_q.pop();
        process_bom(g, a, v);
    }

    // 3. Transitive BFS resolution with Gradle-compatible highest-version-wins
    std::unordered_map<std::string, std::string> best_ver;       // g:a -> highest version
    std::unordered_map<std::string, ArtifactMeta> meta_cache;    // g:a:v -> ArtifactMeta
    std::unordered_set<std::string> expanded;                    // g:a:v already expanded
    std::unordered_map<std::string, std::unordered_set<std::string>> global_excl;

    struct QueueItem {
        std::string g, a, v;
        std::unordered_set<std::string> excl;
    };
    std::queue<QueueItem> q;

    auto enqueue_coord = [&](const std::string& g, const std::string& a, std::string v,
                             const std::unordered_set<std::string>& excl) {
        std::string ga = g + ":" + a;
        v = normalize_version_range(v);
        // Apply BOM / dependencyConstraint version floor (exact Gradle BOM semantics!)
        auto bit = bom_versions.find(ga);
        if (bit != bom_versions.end() && !bit->second.empty()) {
            if (v.empty() || compare_maven_versions(bit->second, v) > 0) {
                v = bit->second;
            }
        }
        if (v.empty()) return;

        auto it = best_ver.find(ga);
        if (it == best_ver.end() || compare_maven_versions(v, it->second) > 0) {
            best_ver[ga] = v;
            q.push({g, a, v, excl});
        }
    };

    for (const auto& spec : opts.artifacts) {
        std::string g, a, v;
        if (parse_coord(spec, g, a, v)) {
            enqueue_coord(g, a, v, {});
        }
    }

    auto load_artifact_meta = [&](const std::string& g, const std::string& a, const std::string& v) -> ArtifactMeta {
        std::string key = g + ":" + a + ":" + v;
        auto it = meta_cache.find(key);
        if (it != meta_cache.end()) return it->second;

        ArtifactMeta m;
        std::string mod_p = fetch_maven_file(g, a, v, a + "-" + v + ".module", repos, opts.offline);
        if (!mod_p.empty()) {
            std::string txt;
            if (read_file_string(mod_p, txt)) {
                parse_gradle_module(txt, opts.prefer_android, false, m);
            }
        }
        if (!m.valid) {
            std::unordered_map<std::string, std::string> props;
            parse_maven_pom_recursive(g, a, v, repos, opts.offline, 0, props, m);
        }
        meta_cache[key] = m;
        return m;
    };

    // Expand in waves so we can fetch metadata in parallel!
    while (!q.empty()) {
        std::vector<QueueItem> wave;
        while (!q.empty()) {
            auto item = std::move(q.front());
            q.pop();
            std::string ga = item.g + ":" + item.a;
            // Skip stale versions that were already superseded by a higher version
            if (best_ver[ga] != item.v) continue;
            std::string key = ga + ":" + item.v;
            if (!expanded.insert(key).second) continue;
            wave.push_back(std::move(item));
        }
        if (wave.empty()) break;

        // Parallel metadata fetch for this wave!
        std::vector<ArtifactMeta> metas(wave.size());
        parallel_for(wave.size(), [&](size_t i) {
            const auto& w = wave[i];
            ArtifactMeta m;
            std::string mod_p = fetch_maven_file(w.g, w.a, w.v, w.a + "-" + w.v + ".module", repos, opts.offline);
            if (!mod_p.empty()) {
                std::string txt;
                if (read_file_string(mod_p, txt)) {
                    parse_gradle_module(txt, opts.prefer_android, false, m);
                }
            }
            if (!m.valid) {
                std::unordered_map<std::string, std::string> props;
                parse_maven_pom_recursive(w.g, w.a, w.v, repos, opts.offline, 0, props, m);
            }
            metas[i] = std::move(m);
        });

        for (size_t i = 0; i < wave.size(); ++i) {
            const auto& w = wave[i];
            const auto& m = metas[i];
            meta_cache[w.g + ":" + w.a + ":" + w.v] = m;
            if (!m.valid) continue;

            // Process any newly discovered BOM imports
            for (const auto& imp : m.imported_boms) {
                bom_q.push(imp);
            }
            while (!bom_q.empty()) {
                auto [bg, ba, bv] = bom_q.front();
                bom_q.pop();
                process_bom(bg, ba, bv);
            }

            // Record constraints (note: Gradle constraints only upgrade if artifact is in graph or version missing)
            for (const auto& kv : m.constraints) {
                auto bi = bom_versions.find(kv.first);
                if (bi == bom_versions.end() || compare_maven_versions(kv.second, bi->second) > 0) {
                    bom_versions[kv.first] = kv.second;
                }
                auto bv = best_ver.find(kv.first);
                if (bv != best_ver.end() && compare_maven_versions(kv.second, bv->second) > 0) {
                    auto col = kv.first.find(':');
                    if (col != std::string::npos) {
                        enqueue_coord(kv.first.substr(0, col), kv.first.substr(col + 1), kv.second, {});
                    }
                }
            }

            // Follow available-at redirect (e.g. androidx.compose.ui:ui -> ui-android)
            if (!m.redirect_group.empty() && !m.redirect_artifact.empty() && !m.redirect_version.empty()) {
                enqueue_coord(m.redirect_group, m.redirect_artifact, m.redirect_version, w.excl);
            }

            // Enqueue transitive dependencies
            for (const auto& dep : m.deps) {
                if (is_excluded(dep.group, dep.artifact, w.excl)) continue;
                std::unordered_set<std::string> next_excl = w.excl;
                next_excl.insert(dep.exclusions.begin(), dep.exclusions.end());
                std::string dv = dep.version;
                if (dv.empty()) {
                    auto ci = m.constraints.find(dep.group + ":" + dep.artifact);
                    if (ci != m.constraints.end()) dv = ci->second;
                }
                enqueue_coord(dep.group, dep.artifact, dv, next_excl);
            }
        }
    }

    // 3b. Prune orphan artifacts from superseded versions by walking ONLY winning best_ver edges from roots!
    std::unordered_set<std::string> reachable_ga;
    {
        struct ReachItem { std::string g, a; std::unordered_set<std::string> excl; };
        std::queue<ReachItem> rq;
        for (const auto& spec : opts.artifacts) {
            std::string g, a, v;
            if (parse_coord(spec, g, a, v)) {
                std::string ga = g + ":" + a;
                if (best_ver.count(ga) && reachable_ga.insert(ga).second) {
                    rq.push({g, a, {}});
                }
            }
        }
        while (!rq.empty()) {
            auto cur = std::move(rq.front());
            rq.pop();
            std::string ga = cur.g + ":" + cur.a;
            auto bv = best_ver.find(ga);
            if (bv == best_ver.end()) continue;
            ArtifactMeta m = load_artifact_meta(cur.g, cur.a, bv->second);
            if (!m.valid) continue;
            if (!m.redirect_group.empty() && !m.redirect_artifact.empty()) {
                std::string rga = m.redirect_group + ":" + m.redirect_artifact;
                if (best_ver.count(rga) && reachable_ga.insert(rga).second) {
                    rq.push({m.redirect_group, m.redirect_artifact, cur.excl});
                }
            }
            for (const auto& dep : m.deps) {
                if (is_excluded(dep.group, dep.artifact, cur.excl)) continue;
                std::string dga = dep.group + ":" + dep.artifact;
                if (best_ver.count(dga) && reachable_ga.insert(dga).second) {
                    std::unordered_set<std::string> nex = cur.excl;
                    nex.insert(dep.exclusions.begin(), dep.exclusions.end());
                    rq.push({dep.group, dep.artifact, std::move(nex)});
                }
            }
        }
    }

    // If prefer_android, drop <name>-jvm when <name>-android in the same group is also present
    if (opts.prefer_android) {
        std::vector<std::string> to_drop;
        for (const auto& ga : reachable_ga) {
            if (ends_with(ga, "-jvm")) {
                std::string android_peer = ga.substr(0, ga.size() - 4) + "-android";
                if (reachable_ga.count(android_peer)) to_drop.push_back(ga);
            }
        }
        for (const auto& d : to_drop) reachable_ga.erase(d);
    }

    // 4. Download winning .jar / .aar binaries in parallel!
    struct TargetArt {
        std::string g, a, v;
        ArtifactMeta meta;
    };
    std::vector<TargetArt> targets;
    for (const auto& kv : best_ver) {
        if (!reachable_ga.count(kv.first)) continue;
        auto col = kv.first.find(':');
        if (col == std::string::npos) continue;
        std::string g = kv.first.substr(0, col);
        std::string a = kv.first.substr(col + 1);
        std::string v = kv.second;
        ArtifactMeta m = load_artifact_meta(g, a, v);
        if (m.packaging == "pom" && m.explicit_filename.empty()) continue;
        targets.push_back({g, a, v, std::move(m)});
    }
    std::sort(targets.begin(), targets.end(), [](const TargetArt& x, const TargetArt& y) {
        if (x.g != y.g) return x.g < y.g;
        return x.a < y.a;
    });

    std::vector<ResolvedArtifact> resolved(targets.size());
    std::atomic<size_t> done_cnt{0};
    std::atomic<size_t> dl_cnt{0};
    std::mutex prog_mu;
    parallel_for(targets.size(), [&](size_t i) {
        const auto& t = targets[i];
        std::string path;
        std::string ext = (t.meta.packaging == "aar") ? "aar" : "jar";

        if (!t.meta.explicit_filename.empty()) {
            // Check local Gradle/mcj cache first under .module's `name` (e.g. material-ripple-release.aar)
            path = fetch_maven_file(t.g, t.a, t.v, t.meta.explicit_filename, repos, true);
            if (!path.empty()) {
                ext = ends_with(t.meta.explicit_filename, ".aar") ? "aar" : "jar";
            }
        }
        bool had_local = !path.empty();
        if (path.empty() && !t.meta.explicit_url.empty()) {
            // Check local cache first before counting as network download
            path = fetch_maven_file(t.g, t.a, t.v, t.meta.explicit_url, repos, true);
            if (!path.empty()) {
                had_local = true;
                ext = ends_with(t.meta.explicit_url, ".aar") ? "aar" : "jar";
            } else if (!opts.offline) {
                path = fetch_maven_file(t.g, t.a, t.v, t.meta.explicit_url, repos, false);
                if (!path.empty()) ext = ends_with(t.meta.explicit_url, ".aar") ? "aar" : "jar";
            }
        }
        if (path.empty()) {
            std::string fn = t.a + "-" + t.v + "." + ext;
            path = fetch_maven_file(t.g, t.a, t.v, fn, repos, true);
            if (!path.empty()) {
                had_local = true;
            } else if (!opts.offline) {
                path = fetch_maven_file(t.g, t.a, t.v, fn, repos, false);
            }
        }
        if (path.empty()) {
            // Try alternate extension (.aar <-> .jar)
            std::string alt_ext = (ext == "aar") ? "jar" : "aar";
            std::string fn = t.a + "-" + t.v + "." + alt_ext;
            path = fetch_maven_file(t.g, t.a, t.v, fn, repos, opts.offline);
            if (!path.empty()) ext = alt_ext;
        }
        size_t finished = ++done_cnt;
        if (!path.empty()) {
            resolved[i] = {t.g, t.a, t.v, ext, path};
            if (!had_local) {
                size_t dn = ++dl_cnt;
                if (opts.progress) {
                    std::lock_guard<std::mutex> lk(prog_mu);
                    std::cout << "    Downloading artifact " << finished << "/" << targets.size()
                              << ": " << t.a << "-" << t.v << "." << ext << " (#" << dn << ")" << std::endl;
                }
            }
        }
    });
    if (opts.progress) {
        std::cout << "    Resolved " << targets.size() << " artifact(s)"
                  << (dl_cnt.load() > 0 ? (" (" + std::to_string(dl_cnt.load()) + " downloaded)") : " (cached)")
                  << std::endl;
    }

    for (auto& r : resolved) {
        if (!r.file_path.empty()) out_artifacts.push_back(std::move(r));
    }

    if (out_artifacts.empty() && !opts.artifacts.empty()) {
        err_out = "Failed to resolve any Maven artifacts (check network/cache and mcj.toml [repositories])";
        return false;
    }

    // 5. Write lockfile for <1ms offline reuse
    if (!opts.lock_file.empty() && !opts.lock_key.empty()) {
        fs::path lp(opts.lock_file);
        if (lp.has_parent_path()) fs::create_directories(lp.parent_path(), ec);
        std::ofstream out(opts.lock_file);
        out << "#KEY=" << opts.lock_key << "\n";
        for (const auto& r : out_artifacts) {
            out << r.group << "\t" << r.artifact << "\t" << r.version << "\t" << r.ext << "\t" << r.file_path << "\n";
        }
    }

    return true;
}

} // namespace mcj
