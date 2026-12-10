// [include/sema.hpp]

#ifndef SEMA_HPP
#define SEMA_HPP

#include <string>
#include <map>
#include <vector>
#include <set>
#include <sstream>
#include "ast.hpp"

struct Symbol {
    std::string name;
    std::string type;
};

// --- NEW: Visibility Context ---
struct VisibilityContext {
    std::set<std::string> visibleModules; // e.g. "core", "math"
    std::set<std::string> visibleSymbols; // e.g. "Vector2"
    // For each named symbol the user explicitly imported via
    // `from X use { name }`, record the package it came from.
    // `lookupTopLevel` uses this to break collisions when two
    // packages export the same function name and the caller's
    // import list says which one they meant.
    std::map<std::string, std::string> visibleSymbolSources; // name → module
    // Per-module alias map (`from X use { y as local }` records
    // `local → y`). Sema dereferences the alias to the source name
    // when looking the symbol up so Codegen sees the canonical
    // FunctionNode / StructNode and the linkage name is preserved.
    // Scoped per-module so two different files can alias the same
    // symbol to different local names without colliding.
    std::map<std::string, std::string> importAliases; // local → source
    // The module aliases this module's own `use X` lines make (`X`, or
    // its `as` name). A `use` binds its alias where every module sees it,
    // so a bare call `name(...)` is a call to a module only in a module
    // that has `name` here — elsewhere (another package's `use .input`)
    // it's the function or builtin of that name.
    std::set<std::string> moduleAliases;
};
// -------------------------------

class Sema {
   public:
    // Non-const so Pass 0 (monomorphization) can synthesize +
    // append specialised StructNodes that downstream passes
    // (including Codegen, which receives the same AST) then see.
    bool analyze(std::vector<std::unique_ptr<Node>>& nodes);
    void setSourceMap(const std::map<std::string, std::string>& sm) { sourceMap = sm; }
    void setUserFile(const std::string& path) { userInputFile = path; }
    static std::string currentClass;

   private:
    std::map<std::string, std::string> sourceMap;
    std::string currentFilePath;   // set per top-level node; used by fatalError
    std::string userInputFile;     // only warn about unused vars in this file
    Node* lastNode = nullptr;      // updated as we walk — used by fatalError for location
    FunctionNode* currentFunctionNode = nullptr;

    // `suggestions` carries "did you mean … ?" candidates the LSP can
    // turn into code actions. Empty on warnings; populated for the
    // undefined-name error path by `Sema::suggestNames`.
    struct ErrorRecord {
        std::string msg, filePath;
        int line, col;
        std::vector<std::string> suggestions;
    };
    std::vector<ErrorRecord> errors;
    // Append unless the same error was already recorded at the same place
    // (a generic body is re-checked per specialization). False if dropped.
    bool addError(ErrorRecord e);
    std::vector<ErrorRecord> warnings;

    // Per-identifier usage table. Filled by resolveVariable on every
    // successful lookup, exposed (via `--symbols-json`) to the LSP for
    // semantic find-references and rename. `scope` mirrors what the
    // declaration-side records use — "module", a struct name, or an
    // enclosing function name — so consumers can match a usage to
    // the right binding without redoing resolution.
   public:
    struct UsageRecord {
        std::string name;
        std::string scope;
        std::string filePath;
        int line = 0;
        int col  = 0;
        // What the name refers to (7.82.0): "local" (a parameter or variable of
        // the function `scope`), "module" (a top-level name), "member" (a field
        // or method of the struct `owner`).
        std::string ref;
        std::string owner;
        // A module's name used through it (`ui.Button`, 7.84.0): `owner` is the
        // module, `declFile` the file that declares it ("" if not known).
        std::string declFile;
    };
    std::vector<UsageRecord> usages;
    // A use of `name` at `at` (its identifier's node: the exact place).
    void recordUsage(const std::string& name, Node* at, const std::string& ref, const std::string& owner = "",
                     const std::string& declFile = "");
    // The struct that declares member `mName` of `sName` (itself or a parent); "" for none.
    std::string memberOwner(const std::string& sName, const std::string& mName);
   private:
    // The function currently being checked; usages encountered while
    // walking its body get this as their `scope`. Empty == "module".
    std::string currentScope = "module";
    // scopeStack's index of the current function's own scope (-1: none):
    // a name found there or above is one of its locals.
    int fnScopeBase = -1;
    void flushErrors();    // print all accumulated errors
    void flushWarnings();  // print all accumulated warnings
    void reportWarning(const std::string& msg, int line = 0, int col = 0,
                       const std::string& filePath = "");

    [[noreturn]] void fatalError(const std::string& msg, int line = 0, int col = 0,
                                 const std::string& filePath = "");
    [[noreturn]] void fatalError(const std::string& msg, Node* node) {
        fatalError(msg, node ? node->line : 0, node ? node->col : 0,
                   node ? node->filePath : "");
    }
    // Non-fatal: record the error and return so analysis can continue.
    // The trailing `suggestions` flavor attaches "did you mean … ?" hints
    // to the diagnostic — the LSP turns these into one CodeAction per
    // suggestion when the diagnostic surfaces in the editor.
    void reportError(const std::string& msg, int line = 0, int col = 0,
                     const std::string& filePath = "");
    void reportError(const std::string& msg,
                     const std::vector<std::string>& suggestions,
                     int line = 0, int col = 0,
                     const std::string& filePath = "");

    // Top-N closest names to `query` from every known scope (locals,
    // params, globals, registered functions, structs, enums,
    // interfaces). Edit-distance cutoff is intentionally small to
    // avoid wild "did you mean Direction" for `print`. Caller is the
    // undefined-name error path.
    std::vector<std::string> suggestNames(const std::string& query, size_t maxN = 3);
    // Top-N closest field/method names on a given struct (walks the
    // parent chain). Used by the `member 'X' not found in 'Y'` path.
    std::vector<std::string> suggestMembers(const std::string& structName,
                                            const std::string& query,
                                            size_t maxN = 3);
    // Top-N closest top-level function names in a specific module.
    // Used by the `module 'X' has no function 'Y'` path so a typo
    // like `net.gte("...")` surfaces `did you mean 'get'?`.
    std::vector<std::string> suggestModuleFunctions(const std::string& modName,
                                                    const std::string& query,
                                                    size_t maxN = 3);
    // Top-N closest variant names for an enum. Used by the
    // `'X' is not a variant of enum 'Y'` path so `Color.Reed`
    // surfaces `did you mean 'Red'?`.
    std::vector<std::string> suggestEnumVariants(const std::string& enumName,
                                                 const std::string& query,
                                                 size_t maxN = 3);
    void checkInitArgCount(const std::string& name, FunctionNode* init,
                           int provided, int line, int col, const std::string& filePath, const std::vector<std::string>& argNames = {});
    // Type-check each positional arg against the corresponding init param.
    // Catches things like `User(name, age_string, gender_string)` where
    // age/gender are declared `Int`/`Gender` — without this, the mismatch
    // falls through to Codegen and surfaces as a malformed-IR crash.
    // `argTypes` is pre-resolved via checkExpression so the caller can use
    // either CallNode::Arg or ConstructorArg without templating.
    void checkInitArgTypes(const std::string& name, FunctionNode* init,
                           const std::vector<std::string>& argTypes,
                           int line, int col, const std::string& filePath, const std::vector<std::string>& argNames = {});

    // --- NEW: Per-Module Visibility Map ---
    std::map<std::string, VisibilityContext> moduleVisibility;
    
    bool isVisible(const std::string& name, const std::string& symbolModule, const std::string& currentModule);
    std::string contextModuleName() const;
    std::string topLevelModule = "main";   // module of the top-level statement being checked
    // --------------------------------------

    std::map<std::string, Symbol> globalSymbols;
    std::map<std::string, StructNode*> structRegistry;
    std::map<std::string, EnumNode*> enumRegistry;
    std::map<std::string, InterfaceNode*> interfaceRegistry;
    std::map<std::string, std::map<std::string, FunctionNode*>> methodRegistry;
    // When two packages define the same top-level function name
    // (e.g. `console.input` and `html.input`), `methodRegistry[""][name]`
    // only stores the last one Pass 1 walked. The losing package's
    // own internal calls to its `input(...)` then route through the
    // winner's signature and trip the arity / type gate with a
    // confusing "expected List but got String" error in unrelated code.
    //
    // This side table keeps every candidate so the call-site lookup
    // can prefer one whose `moduleName` is visible from the calling
    // function's module (via isVisible). Single-candidate names stay
    // out of here — only true collisions are tracked.
    std::map<std::string, std::vector<FunctionNode*>> topLevelOverloads;
    FunctionNode* lookupTopLevel(const std::string& name);
    // Top-level `NAME := value` bindings that should be exportable across
    // modules. Sema fills this during the first walk; `from M use { NAME }`
    // accepts a name iff it's in here (or one of the other registries).
    std::map<std::string, VarDeclNode*> moduleConstRegistry;
    // Tagged-union variant sets (v2.4). Maps the union name to the
    // ordered list of variant identifiers it declares. Used by the
    // match-arm exhaustiveness check — if the scrutinee's declared
    // type is a tagged-union root and one or more variants are
    // missing from the arms (and there's no `_` wildcard), Sema
    // warns. The actual struct registration (one StructNode per
    // variant, parent=union) happens at parse time via desugaring.
    std::map<std::string, std::vector<std::string>> taggedUnionVariants;

    // Monomorphization pre-pass (Pass 0): collect `StructName[Args]`
    // annotations and rewrite them to the specialization's mangled name
    // (`Box__Int`), instantiating it from the GenericTemplate on demand.
    // Tagged unions (no template) keep the v3.1.0 field-only synthesis.
    std::set<std::pair<std::string, std::vector<std::string>>> monoInstantiations;
    void runMonomorphizePrePass(std::vector<std::unique_ptr<Node>>& nodes);
    void collectInstantiationsFromType(const std::string& type);
    void collectInstantiationsInNode(Node* n);
    void rewriteTypeAnnotations(Node* n);
    // `Box[Int]` → `Box__Int` for generic structs; `List[Int]` → `List`
    // for everything else (non-generic bases have no specialization, and
    // an unknown `List__Int` lowered as an untyped pointer).
    std::string monoRewriteType(const std::string& type);

    // v5.4.0 monomorphization: generic structs / top-level functions are
    // re-parsed from their GenericTemplate per concrete instantiation.
    std::vector<std::unique_ptr<Node>>* monoNodes = nullptr;  // analyze()'s list
    bool monoPass1Done = false;
    std::set<std::string> monoFailed;
    // mangled name → (generic base, concrete args); lets inference unify
    // `Box[T]` against an argument of type `Box__Int`.
    std::map<std::string, std::pair<std::string, std::vector<std::string>>> monoOrigin;
    // `extend Name { ... }` blocks per struct name (template + the block's
    // first method, whose module/file the copies inherit).
    std::map<std::string, std::vector<std::pair<std::shared_ptr<GenericTemplate>, FunctionNode*>>> monoExtends;
    bool monoConcreteType(const std::string& t) const;
    std::string monoInstantiateStruct(const std::string& base, const std::vector<std::string>& args);
    std::string monoInstantiateFunction(FunctionNode* fn, const std::vector<std::string>& args);
    void monoAdopt(std::vector<std::unique_ptr<Node>>& fresh, Node* src);
    bool monoInferArgs(const std::vector<std::string>& typeParams,
                       const std::vector<std::string>& paramTypes,
                       const std::vector<std::string>& argTypes,
                       std::vector<std::string>& out) const;
    void registerTopLevel(Node* node);
    // Rewrite specialization names in a diagnostic to the user's
    // spelling: `Box__Int` → `Box[Int]`, `identity__Int` → `identity`.
    std::string monoDisplay(const std::string& msg) const;
    FunctionNode* findMethod(const std::string& cls, const std::string& name) {
        auto cit = methodRegistry.find(cls);
        if (cit == methodRegistry.end()) return nullptr;
        auto fit = cit->second.find(name);
        if (fit == cit->second.end()) return nullptr;
        // Resolving a specialized method counts as a use — it then gets
        // type-checked and compiled (see monoDeferrable).
        if (fit->second && fit->second->isSpecialization && !fit->second->cls.empty())
            monoUsed.insert(fit->second);
        return fit->second;
    }
    // Specialized methods are checked + compiled only once used, like C++
    // template members: `Box[Bool]` mustn't fail on a `triple()` (value * 3)
    // nobody calls. Dunder methods (Codegen calls them implicitly) and
    // interface implementations are always kept.
    std::set<FunctionNode*> monoUsed, monoChecked;
    bool monoDeferrable(FunctionNode* f);
    struct VarInfo { std::string type; bool isConst = false; bool used = false; bool isParam = false; std::string filePath; };
    std::vector<std::map<std::string, VarInfo>> scopeStack;
    std::map<std::string, std::string> globalModuleAliases;
    std::map<std::string, std::string> typeAliases; // name → resolved type

    bool isCompatibleTypes(const std::string &expected, const std::string &actual);
    void checkAssignType(const std::string &target, const std::string &value,
                         const std::string &what, VarDeclNode *node);
    bool isGenericParam(const std::string &t) const;
    int paramIndexFor(FunctionNode* fn, const std::vector<Arg>& args, size_t i);
    // `List[S]` with S a plain (non-generic, non-builtin) struct → "S", else "".
    std::string listElemStruct(const std::string &t) const;
    bool inheritsFromException(const std::string& typeName, const std::string& baseType = "Exception");
    void checkInterfaceConformance(StructNode* s, InterfaceNode* iface);

    // Active generic type params while checking a function/struct body
    std::set<std::string> activeTypeParams;
    
    // (Keep rest of the class unchanged)
    void enterScope();
    void exitScope();
    void defineVariable(const std::string& name, const std::string& type, bool isConst = false, bool isParam = false);

    std::string resolveVariable(const std::string& name, Node* at = nullptr);
    std::string resolveMember(const std::string& structName, const std::string& memberName);
    std::string dynamicFieldType(const std::string& field);

    void checkFunction(FunctionNode* node);
    void checkVarDecl(VarDeclNode* node);
    void checkStatement(Node* node);       // guarded: recovers from an error
    bool isEvidentlyString(Node* e);
    void checkStatementImpl(Node* node);
    // Run `fn` so a fatal error inside it is recorded and checking goes on
    // with the next statement / function (every error in one run, as
    // editors want). Returns false when it failed.
    template <class F> bool recoverable(F&& fn);
    struct SemaAbort {};
    int recoveryDepth = 0;
    static constexpr size_t kMaxErrors = 50;
    void checkIf(IfNode* node);
    void checkWhile(WhileNode* node);
    void checkFor(ForNode* node);
    void checkWith(WithNode* node);
    void checkReturn(ReturnNode* node);
    
    void checkUse(UseNode* node);

    std::string checkExpression(Node* node);
    std::string checkExpressionImpl(Node* node);
    std::string checkLiteral(LiteralNode* node);
    std::string checkBinaryOp(BinaryOpNode* node);
    std::string checkMemberAccess(MemberAccessNode* node);
    std::string checkCall(CallNode* node);
    std::string checkListLiteral(ListLiteralNode* node);
    std::string checkMapLiteral(MapLiteralNode* node);
    std::string checkConstructor(ConstructorNode* node);
};

#endif