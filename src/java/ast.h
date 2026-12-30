#pragma once

#include "classpath/class_reader.h"
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace mcj {

struct TypeRef {
    std::string name; // e.g. "int", "String", "android.os.Build.VERSION"
    std::vector<TypeRef> type_args;
    int array_dims = 0;
    bool is_varargs = false;

    // Populated by sema
    std::string resolved_desc; // e.g. "I", "Ljava/lang/String;", "[B"
};

struct Annotation {
    std::string name;
};

struct ParamDecl {
    TypeRef type;
    std::string name;
    bool is_final = false;
    std::vector<mcj::Annotation> annotations;
};

struct Expr;
struct Stmt;
struct ClassDecl;

using ExprPtr = std::unique_ptr<Expr>;
using StmtPtr = std::unique_ptr<Stmt>;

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
    } kind = IntLit;

    int line = 0;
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
    ExprPtr lhs; // target / receiver / cond / operand
    ExprPtr rhs; // index / then / rhs
    ExprPtr third; // else branch for ternary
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

    // Sema annotations for codegen
    std::string resolved_owner;   // internal name of owning class
    std::string resolved_desc;    // field or method descriptor
    bool is_static_member = false;
    bool is_interface_call = false;
    bool is_super_call = false;
    bool is_varargs_call = false;
    std::string varargs_elem_desc;
    int varargs_fixed_count = 0;
    bool is_type_name = false;    // e.g. `System` in `System.out`
    ConstValue const_val;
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

struct SwitchGroup {
    std::vector<ExprPtr> case_labels; // empty = default
    bool is_default = false;
    std::vector<StmtPtr> stmts;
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
    } kind = Empty;

    int line = 0;
    std::string label;

    // Block / Switch / Try
    std::vector<StmtPtr> stmts;

    // VarDecl / ForEach
    TypeRef var_type;
    bool var_final = false;
    std::vector<VarDeclarator> vars;

    // Expressions
    ExprPtr expr;      // cond / expr / return val / throw val / switch selector / sync lock / foreach iterable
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
    TypeRef return_type;
    std::string name;
    std::vector<std::string> type_params;
    std::vector<ParamDecl> params;
    std::vector<TypeRef> throws_types;
    StmtPtr body; // nullptr for abstract/native/interface methods
    std::vector<mcj::Annotation> annotations;
    int line = 0;

    // Populated by sema
    std::string resolved_desc;
};

struct EnumConstDecl {
    std::string name;
    std::vector<ExprPtr> args;
    std::unique_ptr<ClassDecl> body;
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
    std::string name;
    std::vector<std::string> type_params;
    TypeRef extends_type;
    std::vector<TypeRef> implements_types;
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
    std::string outer_internal; // non-empty if non-static inner / anonymous capturing outer this
    bool captures_outer_this = false;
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
