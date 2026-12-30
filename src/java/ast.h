#pragma once

#include "classpath/class_reader.h"
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace mcj {

struct TypeRef {
    std::string name; // e.g. "int", "String", "android.os.Build.VERSION"
    std::vector<TypeRef> type_args;
    int array_dims = 0;
    bool is_varargs = false;
    // Wildcard kind: 0 = none, 1 = ?, 2 = ? extends T, 3 = ? super T
    uint8_t wildcard = 0;

    // Populated by sema
    std::string resolved_desc; // e.g. "I", "Ljava/lang/String;", "[B"
};

struct Expr;
struct Annotation;

// Copyable annotation element value (JVMS §4.7.16.1)
struct AnnoValue {
    enum Kind : uint8_t { ExprVal, AnnotationVal, ArrayVal } kind = ExprVal;
    std::shared_ptr<Expr> expr;
    std::shared_ptr<Annotation> nested;
    std::vector<AnnoValue> array;
};

struct Annotation {
    std::string name;
    std::vector<std::pair<std::string, AnnoValue>> elements;

    // Populated by sema
    std::string resolved_desc; // e.g. "Lorg/junit/Test;"
    uint8_t retention = 1;     // 0 = SOURCE, 1 = CLASS, 2 = RUNTIME
};

struct ParamDecl {
    TypeRef type;
    std::string name;
    bool is_final = false;
    std::vector<mcj::Annotation> annotations;
};

struct Stmt;
struct ClassDecl;

using ExprPtr = std::unique_ptr<Expr>;
using StmtPtr = std::unique_ptr<Stmt>;

struct SwitchGroup {
    std::vector<ExprPtr> case_labels; // empty = default
    bool is_default = false;
    bool is_arrow = false;
    bool has_null = false;
    std::vector<StmtPtr> stmts;
};

struct Expr {
    enum Kind {
        IntLit, LongLit, FloatLit, DoubleLit, CharLit, BoolLit, StringLit, NullLit,
        Ident, This, Super,
        FieldAccess,
        MethodCall,
        NewObj,
        NewArray,
        ArrayInit,
        ArrayAccess,
        Unary,
        Binary,
        Ternary,
        Cast,
        InstanceOf,
        ClassLit,
        Lambda,
        MethodRef,
        SwitchExpr,
    } kind = IntLit;

    int line = 0;
    int col = 0;
    // Resolved JVM type descriptor by sema (e.g. "I", "Ljava/lang/String;", "V", "<null>")
    std::string type_desc;

    // Literals
    int64_t int_val = 0;
    double float_val = 0.0;
    std::string str_val;
    bool bool_val = false;

    // Ident / Op / Member name
    std::string name;
    std::string op; // "+", "++pre", "++post", "=", "+=", etc.

    // Subexpressions
    ExprPtr lhs; // target / receiver / cond / operand / switch selector
    ExprPtr rhs; // index / then / rhs
    ExprPtr third; // else branch for ternary / qualified outer for outer.new Inner() / bound recv for method ref
    std::vector<ExprPtr> args; // call args / array dims / array init elements

    // Type (Cast, InstanceOf, NewObj, NewArray, ClassLit)
    TypeRef type_ref;
    std::string pattern_var; // Java 16+ `x instanceof Foo f`

    // Anonymous class body for NewObj
    std::unique_ptr<ClassDecl> anon_class;

    // Lambda
    std::vector<ParamDecl> lambda_params;
    StmtPtr lambda_body; // Block or Return-wrapped expr
    ExprPtr lambda_expr;

    // SwitchExpr (Java 14+)
    std::vector<SwitchGroup> switch_groups;
    bool is_exhaustive_switch = false;

    // Sema annotations for codegen
    std::string resolved_owner;   // internal name of owning class
    std::string resolved_desc;    // field or method descriptor
    bool is_static_member = false;
    bool is_interface_call = false;
    bool is_interface_owner = false; // true when resolved_owner is an interface (for invokestatic/invokespecial InterfaceMethodref)
    bool is_private_member = false;
    bool is_super_call = false;
    bool is_varargs_call = false;
    std::string varargs_elem_desc;
    int varargs_fixed_count = 0;
    bool is_type_name = false;    // e.g. `System` in `System.out`
    ConstValue const_val;
    int enum_ordinal = -1;        // >= 0 when switch label is a same-CU enum constant
    // For synthetic lambda/anon lowering
    std::string synthetic_class_name;
    std::vector<std::string> captured_vars;
    std::vector<std::string> captured_types;
    std::string sam_method_name;
    std::string sam_method_desc;
    std::string sam_interface_internal;
    bool captures_this = false;
};

struct CatchClause {
    std::vector<TypeRef> types;
    std::string var_name;
    StmtPtr body;
};

struct VarDeclarator {
    std::string name;
    int extra_array_dims = 0;
    ExprPtr init;
};

struct Stmt {
    enum Kind {
        Empty,
        Block,
        VarDecl,
        ExprStmt,
        If,
        While,
        DoWhile,
        For,
        ForEach,
        Switch,
        Return,
        Throw,
        Break,
        Continue,
        Try,
        Synchronized,
        Assert,
        Labeled,
        LocalClass,
        Yield,
    } kind = Empty;

    int line = 0;
    int col = 0;
    std::string label;

    // Block / Switch / Try
    std::vector<StmtPtr> stmts;

    // VarDecl / ForEach
    TypeRef var_type;
    bool var_final = false;
    std::vector<VarDeclarator> vars;

    // Expressions
    ExprPtr expr;      // cond / expr / return val / throw val / switch selector / sync lock / foreach iterable / yield val
    ExprPtr expr2;     // assert message / for update (or for_updates vector)
    std::vector<ExprPtr> for_updates;

    // Control flow
    StmtPtr init_stmt; // for init
    StmtPtr then_stmt; // if then / loop body / try body / sync body / labeled stmt
    StmtPtr else_stmt; // if else / finally body

    // Try
    std::vector<StmtPtr> resources;
    std::vector<CatchClause> catches;

    // Switch
    std::vector<SwitchGroup> switch_groups;

    // LocalClass
    std::unique_ptr<ClassDecl> local_class;
};

struct FieldDecl {
    uint16_t access_flags = 0;
    TypeRef type;
    std::vector<VarDeclarator> vars;
    std::vector<mcj::Annotation> annotations;
    int line = 0;
};

struct MethodDecl {
    uint16_t access_flags = 0;
    bool is_constructor = false;
    bool is_compact_constructor = false;
    bool is_default_method = false;
    bool is_bridge = false;
    bool is_super_accessor = false;
    std::string bridge_target_desc;
    std::string super_accessor_owner;
    std::string super_accessor_target_name;
    TypeRef return_type;
    std::string name;
    std::vector<std::string> type_params;
    std::vector<TypeRef> type_param_bounds; // parallel to type_params (first bound or empty)
    std::vector<ParamDecl> params;
    std::vector<TypeRef> throws_types;
    StmtPtr body; // nullptr for abstract/native/interface methods
    std::vector<mcj::Annotation> annotations;
    bool has_anno_default = false;
    AnnoValue anno_default;
    int line = 0;
    int col = 0;

    // Optional entry checkcasts for lambda/generic params when SAM desc is erased (parallel to params)
    std::vector<std::string> param_narrow_descs;

    // Populated by sema
    std::string resolved_desc;
};

struct EnumConstDecl {
    std::string name;
    std::vector<ExprPtr> args;
    std::unique_ptr<ClassDecl> body;
    std::string anon_internal_name; // non-empty when enum constant has anonymous subclass body
    int line = 0;
};

struct InitBlock {
    bool is_static = false;
    StmtPtr body;
    int line = 0;
};

struct ClassDecl {
    enum Kind { Class, Interface, Enum, Annotation, Record } kind = Class;
    uint16_t access_flags = 0;
    bool is_sealed = false;
    std::string name;
    std::vector<std::string> type_params;
    std::vector<TypeRef> type_param_bounds; // parallel to type_params (first bound or empty)
    TypeRef extends_type;
    std::vector<TypeRef> implements_types;
    std::vector<TypeRef> permitted_types;
    std::vector<ParamDecl> record_components;
    std::vector<EnumConstDecl> enum_constants;
    std::vector<FieldDecl> fields;
    std::vector<MethodDecl> methods;
    std::vector<InitBlock> init_blocks;
    std::vector<std::unique_ptr<ClassDecl>> nested_classes;
    std::vector<mcj::Annotation> annotations;
    int line = 0;

    // Populated by sema
    std::string internal_name; // e.g. "org/libsdl/app/SDLActivity$1"
    std::string super_internal;
    std::vector<std::string> iface_internals;
    std::vector<std::string> permitted_internals;
    std::string outer_internal; // non-empty if non-static inner / anonymous capturing outer this
    std::string declaring_outer_internal; // non-empty for ALL member nested classes (static or non-static), for InnerClasses attr
    bool captures_outer_this = false;
    bool uses_assert = false;
    std::string top_level_internal;
    // Captured outer local variables for anonymous/local classes
    std::vector<std::pair<std::string, std::string>> captured_locals; // (name, descriptor)
};

struct ImportDecl {
    std::string path; // dot-separated e.g. "android.os.Build" or "android.os" if wildcard
    bool is_static = false;
    bool is_wildcard = false;
};

struct CompilationUnit {
    std::string filename;
    std::string package_name; // dot-separated
    std::vector<ImportDecl> imports;
    std::vector<std::unique_ptr<ClassDecl>> types;
};

} // namespace mcj
