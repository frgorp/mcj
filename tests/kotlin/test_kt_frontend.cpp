// Unit tests & repository scan utility for src/kotlin/kt_frontend.{h,cpp}
// (kt_classify, kt_needs_k2, partition_kotlin_files, parse_kotlin_to_ast).

#include "common/util.h"
#include "kotlin/kt_frontend.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace mcj;

namespace {

int g_pass = 0;
int g_fail = 0;

const char* tier_str(KtTier t) {
    switch (t) {
        case KtTier::NativeMixSafe: return "NativeMixSafe";
        case KtTier::NativeStandalone: return "NativeStandalone";
        case KtTier::RequiresK2: return "RequiresK2";
    }
    return "?";
}

void expect_tier(const char* name, const std::string& src, KtTier expected,
                 const char* reason_substr = nullptr) {
    auto r = kt_classify(src);
    bool needs = kt_needs_k2(src);
    if (needs != (r.tier == KtTier::RequiresK2)) {
        ++g_fail;
        std::fprintf(stderr, "FAIL %s: kt_needs_k2 disagrees with kt_classify\n", name);
        return;
    }
    if (r.tier != expected) {
        ++g_fail;
        std::fprintf(stderr, "FAIL %s: got %s (reason='%s'), expected %s\n",
                     name, tier_str(r.tier), r.reason.c_str(), tier_str(expected));
        return;
    }
    if (expected == KtTier::NativeMixSafe && !r.reason.empty()) {
        ++g_fail;
        std::fprintf(stderr, "FAIL %s: NativeMixSafe must have empty reason, got '%s'\n",
                     name, r.reason.c_str());
        return;
    }
    if (reason_substr && r.reason.find(reason_substr) == std::string::npos) {
        ++g_fail;
        std::fprintf(stderr, "FAIL %s: expected '%s' in reason '%s'\n",
                     name, reason_substr, r.reason.c_str());
        return;
    }
    ++g_pass;
}

void expect_vec(const char* name, const std::vector<size_t>& got, const std::vector<size_t>& exp,
                const std::vector<std::string>& reasons = {}) {
    if (got == exp) { ++g_pass; return; }
    ++g_fail;
    auto fmt = [](const std::vector<size_t>& v) {
        std::string s = "[";
        for (size_t i = 0; i < v.size(); ++i) {
            if (i) s += ", ";
            s += std::to_string(v[i]);
        }
        return s + "]";
    };
    std::fprintf(stderr, "FAIL %s: got %s, expected %s\n", name, fmt(got).c_str(), fmt(exp).c_str());
    for (size_t i = 0; i < reasons.size(); ++i) {
        std::fprintf(stderr, "  reason[%zu] = '%s'\n", i, reasons[i].c_str());
    }
}

void expect_true(const char* name, bool cond) {
    if (cond) ++g_pass;
    else { ++g_fail; std::fprintf(stderr, "FAIL %s\n", name); }
}

int run_unit_tests(const std::string& repo_root) {
    // 1. Comments (incl. nested block comments) and strings/raw strings containing K2 markers stay native
    expect_tier("comments_and_strings_ignored", R"kt(
package demo
// @Composable suspend fun foo() by lazy { 1 }
/* outer /* nested @Serializable sealed class X companion object */ inline fun bar() */
class Greeter(val name: String) {
    fun tag(): String {
        val a = "@Composable suspend by sealed"
        val b = """@Serializable inline fun x() = by"""
        val c = '@'
        return "hi $name: $a $b $c"
    }
}
)kt", KtTier::NativeMixSafe);

    // 2. Plain enum class, plain class, plain interface -> NativeMixSafe
    expect_tier("plain_enum", "package p\nenum class Color { RED, GREEN, BLUE }\n", KtTier::NativeMixSafe);
    expect_tier("enum_with_val", "package p\nenum class Level(val weight: Int) { LOW(1), HIGH(3) }\n", KtTier::NativeMixSafe);
    expect_tier("plain_interface", "package p\ninterface Greeter {\n    fun greet(name: String): String\n}\n", KtTier::NativeMixSafe);
    expect_tier("plain_class_private_field", R"kt(
package p
class Counter {
    private var n: Int = 0
    fun inc(): Int { n = n + 1; return n }
}
)kt", KtTier::NativeMixSafe);
    expect_tier("empty_file", "// just a comment\n", KtTier::NativeMixSafe);
    expect_tier("utf8_bom_and_crlf", "\xEF\xBB\xBFpackage p\r\nenum class E { A, B }\r\n", KtTier::NativeMixSafe);
    expect_tier("var_named_by", "package p\nclass C { fun f(): Int { val by = 1; return by } }\n", KtTier::NativeMixSafe);

    // 3. NativeStandalone constructs
    expect_tier("data_class", "package p\ndata class Pt(val x: Int, val y: Int)\n", KtTier::NativeStandalone, "data class");
    expect_tier("object_decl", "package p\nobject Util { fun add(a: Int, b: Int): Int = a + b }\n", KtTier::NativeStandalone, "object");
    expect_tier("top_level_fun", "package p\nfun main() { println(1) }\n", KtTier::NativeStandalone, "top-level fun");
    expect_tier("top_level_val", "package p\nval X: Int = 42\n", KtTier::NativeStandalone, "top-level prop");
    expect_tier("internal_class", "package p\ninternal class Secret\n", KtTier::NativeStandalone, "internal");
    expect_tier("primary_var", "package p\nclass Box(var x: Int)\n", KtTier::NativeStandalone, "var property");
    expect_tier("is_bool_prop", "package p\nclass Flag(val isReady: Boolean)\n", KtTier::NativeStandalone, "is-boolean");
    expect_tier("generic_class", "package p\nclass Box<T>(val v: T)\n", KtTier::NativeStandalone, "generic type");
    expect_tier("public_body_prop", "package p\nclass C { val x: Int = 1 }\n", KtTier::NativeStandalone, "body property");

    // 4. RequiresK2 constructs
    expect_tier("k2_composable", "@Composable fun Screen() {}\n", KtTier::RequiresK2, "@Composable");
    expect_tier("k2_serializable", "@Serializable data class D(val a: Int)\n", KtTier::RequiresK2, "@Serializable");
    expect_tier("k2_suspend", "interface S { suspend fun load(): String }\n", KtTier::RequiresK2, "suspend");
    expect_tier("k2_sealed", "sealed class Res\n", KtTier::RequiresK2, "sealed");
    expect_tier("k2_companion", "class A { companion object { val X = 1 } }\n", KtTier::RequiresK2, "companion");
    expect_tier("k2_by_delegation", "class A(b: Runnable) : Runnable by b\n", KtTier::RequiresK2, "by");
    expect_tier("k2_inline", "inline fun runIt(x: Int): Int = x\n", KtTier::RequiresK2, "inline");
    expect_tier("k2_default_param_fun", "class A { fun f(x: Int = 1): Int = x }\n", KtTier::RequiresK2, "default param");
    expect_tier("k2_default_param_ctor", "class A(val x: Int = 1)\n", KtTier::RequiresK2, "default param");
    expect_tier("k2_named_arg", "class A { fun g(x: Int): Int = x; fun f(): Int = g(x = 1) }\n", KtTier::RequiresK2, "named arg");
    expect_tier("k2_ext_fun", "fun String.shout(): String = this\n", KtTier::RequiresK2, "extension fun");
    expect_tier("k2_ext_prop", "val String.firstChar: Char\n    get() = 'a'\n", KtTier::RequiresK2);
    expect_tier("k2_object_expr", "class A { fun r(): Runnable = object : Runnable { override fun run() {} } }\n", KtTier::RequiresK2, "object :");
    expect_tier("k2_custom_getter", "class A { val x: Int get() = 1 }\n", KtTier::RequiresK2, "custom accessor");
    expect_tier("k2_destructuring", "fun f(p: Any) { val (a, b) = p }\n", KtTier::RequiresK2, "destructuring");
    expect_tier("k2_class_ref", "class A { fun c(): Any = A::class }\n", KtTier::RequiresK2, "::");
    expect_tier("k2_as_safe", "class A { fun c(x: Any): String? = x as? String }\n", KtTier::RequiresK2, "as?");
    expect_tier("k2_not_is", "class A { fun c(x: Any): Boolean = x !is String }\n", KtTier::RequiresK2, "!is");
    expect_tier("k2_in_expr", "class A { fun c(x: Int): Boolean = x in 1..5 }\n", KtTier::RequiresK2, "in");
    expect_tier("k2_import_alias", "import java.util.Date as JDate\nclass A\n", KtTier::RequiresK2, "import alias");
    expect_tier("k2_file_anno", "@file:JvmName(\"Foo\")\npackage p\nclass A\n", KtTier::RequiresK2, "@file:");
    expect_tier("k2_jvm_anno", "class A { @JvmField val x: Int = 1 }\n", KtTier::RequiresK2, "@Jvm*");
    expect_tier("k2_label", "class A { fun f() { loop@ while (true) break@loop } }\n", KtTier::RequiresK2, "label@");
    expect_tier("k2_variance_out", "interface Box<out T>\n", KtTier::RequiresK2, "variance");
    expect_tier("k2_variance_in", "interface Sink<in T>\n", KtTier::RequiresK2, "variance");
    expect_tier("k2_trailing_lambda", "class A { fun f() { run { } } }\n", KtTier::RequiresK2);
    expect_tier("k2_stdlib_let", "class A { fun f(s: String?) { s?.let { } } }\n", KtTier::RequiresK2);
    expect_tier("k2_stdlib_listof", "class A { fun f(): Any = listOf(1, 2) }\n", KtTier::RequiresK2, "listOf");
    expect_tier("k2_iface_prop", "interface I { val x: Int }\n", KtTier::RequiresK2, "interface property");
    expect_tier("k2_iface_default_fun", "interface I { fun f(): Int = 1 }\n", KtTier::RequiresK2, "interface default fun");
    expect_tier("k2_const_val", "object O { const val X = 1 }\n", KtTier::RequiresK2, "const val");
    expect_tier("k2_value_class", "value class Id(val raw: Int)\n", KtTier::RequiresK2, "value class");
    expect_tier("k2_annotation_class", "annotation class MyAnno\n", KtTier::RequiresK2, "annotation class");
    expect_tier("k2_fun_interface", "fun interface Cb { fun go() }\n", KtTier::RequiresK2, "fun interface");
    expect_tier("k2_typealias", "typealias Str = String\n", KtTier::RequiresK2, "typealias");
    expect_tier("k2_lateinit", "class A { lateinit var s: String }\n", KtTier::RequiresK2, "lateinit");
    expect_tier("k2_vararg", "class A { fun f(vararg xs: Int) {} }\n", KtTier::RequiresK2, "vararg");
    expect_tier("k2_operator", "class A { operator fun plus(o: A): A = this }\n", KtTier::RequiresK2, "operator");
    expect_tier("k2_infix", "class A { infix fun fuse(o: A): A = this }\n", KtTier::RequiresK2, "infix");
    expect_tier("k2_tailrec", "class A { tailrec fun f(n: Int): Int = if (n == 0) 0 else f(n - 1) }\n", KtTier::RequiresK2, "tailrec");
    expect_tier("k2_inner", "class A { inner class B }\n", KtTier::RequiresK2, "inner");
    expect_tier("k2_generic_fun", "class A { fun <T> id(x: T): T = x }\n", KtTier::RequiresK2, "generic fun");
    expect_tier("k2_func_type", "class A { fun f(cb: (Int) -> Unit) {} }\n", KtTier::RequiresK2, "function type");
    expect_tier("k2_subjectless_when", "class A { fun f(x: Int): Int = when { else -> 0 } }\n", KtTier::RequiresK2, "subjectless when");
    expect_tier("k2_elvis_return", "class A { fun f(s: String?): String { val x = s ?: return \"\"; return x } }\n", KtTier::RequiresK2, "elvis jump");
    expect_tier("k2_raw_string_escape", "class A { val s = \"\"\"\\d+\"\"\" }\n", KtTier::RequiresK2, "raw string escape");
    expect_tier("k2_complex_template", "class A { fun f(a: Boolean): String = \"${if (a) \"x\" else \"y\"}\" }\n", KtTier::RequiresK2, "complex string template");
    expect_tier("k2_backtick_ident", "class A { fun `my test`() {} }\n", KtTier::RequiresK2, "backtick");
    expect_tier("k2_unterminated_comment", "/* /* unclosed */ class A\n", KtTier::RequiresK2, "unterminated comment");
    expect_tier("k2_secondary_ctor", "class A { constructor(x: Int) }\n", KtTier::RequiresK2, "secondary constructor");
    expect_tier("k2_uint", "class A(val x: UInt)\n", KtTier::RequiresK2, "UInt");

    // 5. KotlinCoreTest.kt -> NativeStandalone
    {
        std::string core_src;
        std::string path = (fs::path(repo_root) / "tests/fixtures/KotlinCoreTest.kt").string();
        expect_true("read_kotlin_core_test", read_file_string(path, core_src));
        expect_tier("kotlin_core_test", core_src, KtTier::NativeStandalone);
        Diagnostics diag;
        auto cu = parse_kotlin_to_ast(path, core_src, diag);
        expect_true("parse_kotlin_core_test_ok", cu && !diag.has_errors());
    }

    // 6. All-native batch -> 100% native_indices
    {
        std::vector<std::string> names = {"Color.kt", "Point.kt", "Main.kt"};
        std::vector<std::string> srcs = {
            "package p\nenum class Color { RED, BLUE }\n",
            "package p\ndata class Point(val x: Int, val y: Int)\n",
            "package p\nfun main() { println(Point(1, 2).toString()) }\n",
        };
        auto part = partition_kotlin_files(names, srcs);
        expect_vec("all_native_native", part.native_indices, {0, 1, 2}, part.reasons);
        expect_vec("all_native_k2", part.k2_indices, {}, part.reasons);
    }

    // 7. Mixed batch:
    //  0: Color.kt (NativeMixSafe, enum referenced by K2) -> stays native!
    //  1: Plain.kt (NativeMixSafe, independent class) -> stays native!
    //  2: Screen.kt (RequiresK2, @Composable, refs Color & User) -> K2
    //  3: UsesScreen.kt (NativeMixSafe, refs Screen) -> promoted to K2!
    //  4: User.kt (NativeStandalone data class, referenced by Screen) -> promoted to K2!
    //  5: LeafUtil.kt (NativeStandalone object, NOT referenced by K2, refs Color) -> stays native!
    //  6: TransitiveMix.kt (NativeMixSafe, refs User [which promoted]) -> promoted to K2!
    //  7: OtherPkgLeaf.kt (NativeStandalone data class named `User` in different pkg, NOT imported by Screen) -> stays native!
    {
        std::vector<std::string> names = {
            "Color.kt", "Plain.kt", "Screen.kt", "UsesScreen.kt",
            "User.kt", "LeafUtil.kt", "TransitiveMix.kt", "OtherPkgLeaf.kt",
        };
        std::vector<std::string> srcs = {
            "package app\nenum class Color { RED, GREEN }\n",
            "package app\nclass Plain(val n: Int)\n",
            "package app\n@Composable fun Screen(u: User, c: Color) {}\n",
            "package app\nclass UsesScreen { fun show() { Screen(User(1), Color.RED) } }\n",
            "package app\ndata class User(val id: Int)\n",
            "package app\nobject LeafUtil { fun fav(): Color = Color.RED }\n",
            "package app\nclass TransitiveMix(val u: User)\n",
            "package other\ndata class User(val id: Int)\n",
        };
        auto part = partition_kotlin_files(names, srcs);
        expect_vec("mixed_native", part.native_indices, {0, 1, 5, 7}, part.reasons);
        expect_vec("mixed_k2", part.k2_indices, {2, 3, 4, 6}, part.reasons);
    }

    // 8. Cross-package explicit import, wildcard import, FQN, and typealias promotion
    {
        std::vector<std::string> names = {"m/Model.kt", "m/Alias.kt", "u/K2.kt", "u/RefAlias.kt", "u/RefFqn.kt"};
        std::vector<std::string> srcs = {
            "package m\ndata class Model(val x: Int)\n",
            "package m\ntypealias MyId = String\n",
            "package u\nimport m.Model\n@Composable fun View(x: Model) {}\n",
            "package u\nimport m.*\nclass RefAlias(val id: MyId)\n",
            "package u\nclass RefFqn(val id: m.MyId)\n",
        };
        auto part = partition_kotlin_files(names, srcs);
        expect_vec("cross_pkg_native", part.native_indices, {}, part.reasons);
        expect_vec("cross_pkg_k2", part.k2_indices, {0, 1, 2, 3, 4}, part.reasons);
    }

    // 9. Parser error on unknown token inside class body (not silently dropped)
    {
        Diagnostics diag;
        parse_kotlin_to_ast("Bad.kt", "class Bad { `weird` }\n", diag);
        expect_true("parser_rejects_bad_class_tok", diag.has_errors());
    }

    std::printf("kt_frontend unit tests: %d/%d passed (%d failed)\n", g_pass, g_pass + g_fail, g_fail);
    return g_fail == 0 ? 0 : 1;
}

void scan_repo(const std::string& label, const fs::path& dir) {
    if (!fs::is_directory(dir)) {
        std::printf("=== %s: not found (%s) ===\n", label.c_str(), dir.c_str());
        return;
    }
    std::vector<std::string> files;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(dir, ec); it != fs::recursive_directory_iterator(); ++it) {
        if (it->is_directory()) {
            std::string fn = it->path().filename().string();
            if (fn == "build" || fn == ".gradle" || fn == ".git") {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (it->is_regular_file() && it->path().extension() == ".kt") {
            files.push_back(it->path().string());
        }
    }
    std::sort(files.begin(), files.end());
    std::vector<std::string> srcs(files.size());
    for (size_t i = 0; i < files.size(); ++i) read_file_string(files[i], srcs[i]);

    auto run_split = [&](const std::string& tag, const std::vector<size_t>& idxs) {
        std::vector<std::string> fsub, ssub;
        for (size_t i : idxs) { fsub.push_back(files[i]); ssub.push_back(srcs[i]); }
        int c_mix = 0, c_stand = 0, c_k2 = 0;
        std::map<std::string, int> reason_counts;
        for (size_t i = 0; i < ssub.size(); ++i) {
            auto r = kt_classify(ssub[i]);
            if (r.tier == KtTier::NativeMixSafe) ++c_mix;
            else if (r.tier == KtTier::NativeStandalone) ++c_stand;
            else { ++c_k2; reason_counts[r.reason]++; }
        }
        auto part = partition_kotlin_files(fsub, ssub);
        std::printf("=== %s [%s]: %zu .kt files | classify: mix=%d standalone=%d k2=%d | partition: native=%zu k2=%zu ===\n",
                    label.c_str(), tag.c_str(), fsub.size(), c_mix, c_stand, c_k2,
                    part.native_indices.size(), part.k2_indices.size());
        for (size_t i : part.native_indices) {
            auto rel = fs::relative(fsub[i], dir, ec).string();
            auto r = kt_classify(ssub[i]);
            std::printf("  NATIVE (%s): %s%s\n", tier_str(r.tier), rel.c_str(),
                        r.reason.empty() ? "" : (" [" + r.reason + "]").c_str());
        }
        std::vector<std::pair<int, std::string>> sorted_r;
        for (const auto& [k, v] : reason_counts) sorted_r.push_back({v, k});
        std::sort(sorted_r.begin(), sorted_r.end(), [](const auto& a, const auto& b) {
            return a.first != b.first ? a.first > b.first : a.second < b.second;
        });
        std::printf("  Top K2 reasons:");
        for (size_t i = 0; i < sorted_r.size() && i < 8; ++i) {
            std::printf(" %s=%d", sorted_r[i].second.c_str(), sorted_r[i].first);
        }
        std::printf("\n");
    };

    std::vector<size_t> main_idxs, test_idxs, all_idxs;
    for (size_t i = 0; i < files.size(); ++i) {
        all_idxs.push_back(i);
        if (files[i].find("/src/test/") != std::string::npos ||
            files[i].find("/src/androidTest/") != std::string::npos) {
            test_idxs.push_back(i);
        } else {
            main_idxs.push_back(i);
        }
    }
    if (!main_idxs.empty()) run_split("main", main_idxs);
    if (!test_idxs.empty()) run_split("test", test_idxs);
}

} // namespace

int main(int argc, char** argv) {
    if (argc >= 3 && std::string(argv[1]) == "--scan") {
        for (int i = 2; i < argc; ++i) {
            fs::path p(argv[i]);
            scan_repo(p.filename().string(), p);
        }
        return 0;
    }
    std::string repo = (argc >= 2) ? argv[1] : ".";
    return run_unit_tests(repo);
}
