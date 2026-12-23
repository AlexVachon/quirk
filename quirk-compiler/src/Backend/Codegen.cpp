#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Type.h"
#include "llvm/IR/Verifier.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/Transforms/IPO/PassManagerBuilder.h"
#include "llvm/Transforms/Utils.h"
#include "llvm/Transforms/Scalar.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/Transforms/IPO.h"
// Used directly (GCC's headers happen to pull these in; MSVC's don't).
#include "llvm/Pass.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/Host.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Target/TargetOptions.h"

#include <filesystem>
#include "LineStorePass.hpp"
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <vector>

#include "ast.hpp"

#include "../Core/ErrorCodes.hpp"
#include "typenames.hpp"
#include "TypeGen.hpp"
#include "BoxInt.hpp"
#include "CoerceGen.hpp"
#include "VariableGen.hpp"
#include "MathGen.hpp"
#include "StructGen.hpp"
#include "BuiltinGen.hpp"
#include "TypeExtensions.hpp"
#include "ControlFlowGen.hpp"
#include "EnumGen.hpp"


using namespace llvm;

class LLVMCodegen {
    std::unique_ptr<LLVMContext> pCtx;  // heap-allocated so ownership can be transferred to JIT
    LLVMContext& Context;
    std::unique_ptr<Module> TheModule;
    IRBuilder<> Builder;

    bool verbose = false;
    // LLVM optimization level (0..3). Default 1 — runs the minimal pass set
    // the JIT needs for correctness. See `runOptimizations` for details.
    int  optLevel = 1;
    // When true, every statement-level handleStatement call emits a hook
    // into the IR that gives the runtime a chance to pause at qdb. Off by
    // default so non-debug runs pay zero overhead.
    bool debugMode = false;

    std::map<std::string, bool> variadicFunctions;
    std::map<std::string, FunctionNode*> functionDeclarations;
    // (moduleName, funcName) → FunctionNode*  — populated alongside
    // functionDeclarations so `csv.write(...)` can resolve to Csv_write
    // even when another module also defines a top-level `write`. The bare-
    // name map can only hold one entry per name; this disambiguates.
    std::map<std::pair<std::string, std::string>, FunctionNode*> moduleFunctionIndex;
    // Per-struct method registry: structName → methodName → FunctionNode.
    // Used by the binary-op overload dispatch to find e.g.
    // `Core_Collections_List_List___add` from a bare-`List` operand
    // type without having to know the module prefix at the call site.
    std::map<std::string, std::map<std::string, FunctionNode*>> structMethodNodes;
    std::map<std::string, StructType*> StructTypes;

    std::map<std::string, std::vector<std::string>> structHierarchy;
    // Structs whose name may be used as a value (a constructor Callable).
    std::set<std::string> constructibleStructs;
    // Struct → the source file declaring it (for run-time reflection).
    std::map<std::string, std::string> structFiles;
    // Interfaces: method → declared return type, and the interfaces each
    // extends. Interface-typed values are untyped pointers (an interface
    // has no layout), so calls through one dispatch on the object's
    // runtime type — see emitInterfaceDispatch.
    std::map<std::string, std::map<std::string, std::string>> interfaceMethods;
    std::map<std::string, std::vector<std::string>> interfaceExtends;
    // Each struct's declared parents and interfaces (structHierarchy keeps
    // only struct parents; Sema files interfaces under StructNode::interfaces).
    std::map<std::string, std::vector<std::string>> declaredParents;
    // Local name → interface type, for parameters / variables declared
    // with one (reset per function, like varEnumTypes).
    std::map<std::string, std::string> varInterfaceTypes;
    // Local name → interface, for `xs: List[Shape]`: its loop variable is
    // a Shape.
    std::map<std::string, std::string> varListOfInterface;

    // Virtual dispatch tables
    // Virtual-dispatch state moved into StructGen (v2.3.3 locality
    // refactor, sibling of the EnumGen extraction). Read at this site
    // via `structGen->isVtableEligible(name)` / `getOverrides(...)` /
    // `getTypeId(name)`. The old `structTypeIds` duplicate is gone —
    // `structGen->getTypeId(name)` reads straight from typeIdMap.

    // Enum state — moved into EnumGen (v2.3.2 locality refactor).
    // `enumGen` owns the registries; the reference aliases below let
    // the existing inline dispatch keep using `enumVariants[X]` /
    // `backedEnums[X]` syntax unchanged. Writes go through the EnumGen
    // accessor methods (registerEnum / trackVarEnum); reads via these
    // refs hit the same underlying maps.
    EnumGen enumGen{Context, nullptr, Builder, StructTypes};
    std::map<std::string, std::vector<std::string>>& enumVariants{*enumGen.variantsRegistryPtr()};
    std::map<std::string, std::string>&              varEnumTypes{*enumGen.varEnumTypesPtr()};
    using BackedEnumInfo = EnumGen::BackedEnumInfo;
    std::map<std::string, BackedEnumInfo>&           backedEnums{*enumGen.backedEnumsPtr()};
    // (struct name, field name) → declared field type. Populated in
    // the same Pass-1 walk that registers struct layouts; used so
    // `self.gender.value` (gender: Gender on the struct) can resolve
    // to the right backed-enum runtime helper.
    std::map<std::string, std::map<std::string, std::string>> structFieldTypes;
    // True for expressions that can be evaluated twice harmlessly
    // (literals, variables, field reads, arithmetic / comparisons on them).
    bool isPureExpr(Node* n) {
        if (!n) return true;
        if (dynamic_cast<LiteralNode*>(n)) return true;
        if (auto m = dynamic_cast<MemberAccessNode*>(n)) return isPureExpr(m->object.get());
        if (auto b = dynamic_cast<BinaryOpNode*>(n)) return isPureExpr(b->left.get()) && isPureExpr(b->right.get());
        return false;
    }

    // Calls re-generated on the String path of a runtime String-or-struct
    // choice (see the untyped-receiver dispatch in handleCall).
    std::set<CallNode*> forcedStringCalls;
    // A `x?.m()` / `x?.f` whose value is a number or a Bool -> the i1 "x was
    // null" (that value is 0 / false then): `x?.length() != null` reads it.
    std::map<Value*, Value*> safeNullFlags;
    int dynRecvCounter = 0;

    std::map<std::string, std::string> sourceMap;
    std::string currentFilePath;

    std::unique_ptr<TypeGen> typeGen;
    std::unique_ptr<ControlFlowGen> flowGen;
    std::unique_ptr<StructGen> structGen;
    std::unique_ptr<BuiltinGen> builtinGen;
    // Generic base → its monomorphized specializations (`Box` →
    // [`Box__Int`, ...]); drives emitGenericGuard.
    std::map<std::string, std::vector<std::string>> genericSpecs;
    std::unique_ptr<VariableGen> varGen;
    std::unique_ptr<MathGen> mathGen;
    std::unique_ptr<TypeExtensions> typeExtensions;

   public:
    static std::string currentCodegenClass;
    // True while emitting code for a top-level statement at module scope
    // (i.e. inside the prologue of `main` for a module's free statements).
    // When set, `handleVarDecl` materialises module-level vars as LLVM
    // GlobalVariables so they're visible from other functions.
    bool inModuleScope = false;
    std::map<std::string, std::string> activeModuleAliases;
    std::map<std::string, std::string> callableReturnTypes; // varName → inferred return type
    // `f := greet` — a local bound to a named function. Calls through it
    // compile as direct calls, so omitted defaulted arguments are filled
    // in (through the Callable they arrived as garbage: "null ednull").
    std::map<std::string, std::string> functionAliasVars;
    std::map<std::string, int> variadicCallableStart;       // varName → first variadic arg index (-1 = not variadic)
    // Whose variable the two maps above describe: "<global>" or the LLVM
    // function a local lives in. Keyed by name alone, a global `f := fn() =>
    // true` leaked into every function with a parameter `f` (Result.map's
    // `f(...)` was unboxed as Bool — malformed IR).
    std::map<std::string, std::string> callableOwner;

    // True when the callable facts recorded for `name` are about the
    // variable `name` means here.
    bool callableFactsApply(const std::string& name) {
        auto it = callableOwner.find(name);
        if (it == callableOwner.end()) return true;
        if (it->second == "<global>") return !varGen->isLocal(name);
        BasicBlock* bb = Builder.GetInsertBlock();
        return bb && bb->getParent() && bb->getParent()->getName() == it->second;
    }
    std::set<std::string> externBoolReturnFunctions;       // LLVM names widened i1→i32 for C ABI

    // Cache: function name → synthesized `i8*(i8* env, i8*…)` thunk Function*.
    // One thunk per function, reused on every "function-as-value" reference
    // (passing a function name where a Callable is expected, storing it in a
    // variable, returning it). See getOrCreateFunctionThunk().
    std::map<std::string, Function*> functionThunkCache;

    void setVerbose(bool v) { verbose = v; }
    void setOptLevel(int o) { optLevel = (o < 0 ? 0 : o > 3 ? 3 : o); }
    void setDebugMode(bool d) {
        debugMode = d;
        // varGen is built in the ctor before this setter runs, so push the
        // flag through whenever it lands. Module pointer is stable for the
        // life of the codegen.
        if (varGen) varGen->setDebugMode(d, TheModule.get());
    }

    void setSourceMap(const std::map<std::string, std::string>& sm) { sourceMap = sm; }
    // The user's entry file (absolute); names the `main` frame in tracebacks.
    void setEntryFile(const std::string& f) { entryFile = f; }
    // The compiler's version, handed to the runtime at startup (sys.version()).
    void setQuirkVersion(const std::string& v) { quirkVersion = v; }
    std::string quirkVersion = qpm::QUIRK_VERSION;   // Compiler.cpp includes PackageManager.hpp first
    std::string entryFile;
    // `quirk bundle`: struct source files recorded relative to this folder
    // (the entry's), so code that finds files next to them at run time —
    // live's component templates — finds them in the bundle, wherever it's
    // copied, run from its folder. "" (the default): absolute paths.
    std::string relativeFilesRoot;
    void setRelativeFilesRoot(const std::string& r) { relativeFilesRoot = r; }
    // This function's shadow-frame cur_line slot (from quirk_push_frame_l)
    // and its source file; handleStatement stores each statement's line.
    Value* curLineSlot = nullptr;
    std::string curLineFile;
    // Same file, however it's spelled: the parser stores some nodes'
    // paths relative to the cwd (`tests/x.qk`) and others absolute.
    std::map<std::string, std::string> canonPathCache;
    const std::string& canonPath(const std::string& p) {
        auto it = canonPathCache.find(p);
        if (it != canonPathCache.end()) return it->second;
        std::error_code ec;
        std::string c = std::filesystem::weakly_canonical(std::filesystem::absolute(p, ec), ec).string();
        if (ec || c.empty()) c = p;
        return canonPathCache.emplace(p, c).first->second;
    }

    // How a function appears in tracebacks: `P.label`, not `P_label`.
    static std::string frameName(const FunctionNode* fn) {
        // `async define f`'s body is compiled as `f__async_impl`.
        static const std::string kAsync = "__async_impl";
        if (fn->cls.empty() && fn->name.size() > kAsync.size() &&
            fn->name.compare(fn->name.size() - kAsync.size(), kAsync.size(), kAsync) == 0)
            return fn->name.substr(0, fn->name.size() - kAsync.size());
        std::string n = fn->name;
        if (n.size() > kAsync.size() && n.compare(n.size() - kAsync.size(), kAsync.size(), kAsync) == 0)
            n = n.substr(0, n.size() - kAsync.size());
        const std::string& c = fn->cls;
        if (!c.empty() && n.size() > c.size() && n.compare(0, c.size(), c) == 0 && n[c.size()] == '_')
            return c + "." + (n.compare(c.size(), std::string::npos, "__init") == 0
                              ? n.substr(c.size()) : n.substr(c.size() + 1));
        return n;
    }

    FunctionCallee pushFrameLFn() {
        Type* i8p = Type::getInt8PtrTy(Context);
        return TheModule->getOrInsertFunction("quirk_push_frame_l",
            PointerType::getUnqual(Type::getInt32Ty(Context)), i8p, i8p, Type::getInt32Ty(Context));
    }

    // `Int(x)` (toInt) / `Double(x)` of an Int, Double, Bool, String or an
    // untyped value. nullptr for anything else (the caller falls back).
    Value* emitNumericConversion(bool toInt, Node* argNode) {
        Value* v = handleExpression(argNode);
        if (!v) return nullptr;
        Type* i64 = Type::getInt64Ty(Context);
        Type* dbl = Type::getDoubleTy(Context);
        Type* t = v->getType();
        Type* want = toInt ? i64 : dbl;
        if (t->isIntegerTy(1)) v = Builder.CreateZExt(v, i64, "conv_b2i"), t = i64;
        if (t->isIntegerTy())
            return toInt ? Builder.CreateIntCast(v, i64, true, "conv_i2i")
                         : Builder.CreateSIToFP(v, dbl, "conv_i2d");
        if (t->isDoubleTy() || t->isFloatTy())
            return toInt ? Builder.CreateFPToSI(v, i64, "conv_d2i")
                         : Builder.CreateFPExt(v, dbl, "conv_d2d");
        if (!t->isPointerTy()) return nullptr;
        Type* el = t->getPointerElementType();
        if (el->isStructTy() && StructTypes.count("String")) {
            std::string sn = cast<StructType>(el)->getName().str();
            if (sn.rfind("struct.", 0) == 0) sn = sn.substr(7);
            if (sn == "String" || structGen->inheritsFrom(sn, "String")) {
                Value* str = Builder.CreateBitCast(v, PointerType::getUnqual(StructTypes["String"]));
                FunctionCallee fn = TheModule->getOrInsertFunction(
                    toInt ? "Core_String_String_to_int" : "Core_String_String_to_float",
                    FunctionType::get(want, {str->getType()}, false));
                return Builder.CreateCall(fn, {str}, toInt ? "conv_s2i" : "conv_s2d");
            }
        }
        // Untyped (Any, a List element, ...): the runtime reads what it holds.
        Type* i8p = Type::getInt8PtrTy(Context);
        Value* raw = Builder.CreateBitCast(v, i8p);
        FunctionCallee fn = TheModule->getOrInsertFunction(
            toInt ? "quirk_convert_to_int" : "quirk_convert_to_double",
            FunctionType::get(want, {i8p}, false));
        return Builder.CreateCall(fn, {raw}, toInt ? "conv_o2i" : "conv_o2d");
    }

    [[noreturn]] void fatalError(const std::string& rawMsg, int line, int col) {
        const std::string msg = quirk::displayTypeNames(rawMsg);
        std::cerr << quirk::errorTag(msg) << msg << "\n";

        if (line > 0) {
            if (!currentFilePath.empty())
                std::cerr << " --> " << currentFilePath << ":" << line << ":" << col << "\n";
            else
                std::cerr << " --> line " << line << ":" << col << "\n";

            if (!currentFilePath.empty() && sourceMap.count(currentFilePath)) {
                const std::string& src = sourceMap.at(currentFilePath);
                int cur = 1;
                std::string lineText;
                std::istringstream ss(src);
                while (std::getline(ss, lineText)) {
                    if (cur++ == line) break;
                }
                std::string ln = std::to_string(line);
                int caretOff = (col > 1) ? col - 1 : 0;
                std::cerr << std::string(ln.size(), ' ') << " |\n";
                std::cerr << ln << " | " << lineText << "\n";
                std::cerr << std::string(ln.size(), ' ') << " | "
                          << std::string(caretOff, ' ')
                          << "\033[1;33m^--- here\033[0m\n\n";
            }
        }

        exit(1);
    }

    static void setHostTarget(Module& M) {
        InitializeNativeTarget();
        std::string triple = sys::getDefaultTargetTriple();
        std::string err;
        const Target* target = TargetRegistry::lookupTarget(triple, err);
        if (!target) return;
        std::unique_ptr<TargetMachine> tm(target->createTargetMachine(
            triple, "generic", "", TargetOptions(), Optional<Reloc::Model>(Reloc::PIC_)));
        if (!tm) return;
        M.setTargetTriple(triple);
        M.setDataLayout(tm->createDataLayout());
    }

    LLVMCodegen() : pCtx(std::make_unique<LLVMContext>()), Context(*pCtx), Builder(Context) {
        TheModule = std::make_unique<Module>("QuirkCompiler", Context);
        // Lay structs out exactly as the host C compiler does. Without a
        // data layout LLVM falls back to its default one, where i64 is
        // only 4-aligned: `{ i32, i64 }` put the Int at offset 4 while the
        // runtime (and the final machine code) put it at 8, and the
        // optimizer folded field reads to the wrong offset.
        setHostTarget(*TheModule);
        enumGen.setModule(TheModule.get());
        typeGen = std::make_unique<TypeGen>(Context, StructTypes);
        flowGen = std::make_unique<ControlFlowGen>(Context, TheModule.get(), Builder);
        structGen = std::make_unique<StructGen>(Context, TheModule.get(), Builder, StructTypes);
        builtinGen = std::make_unique<BuiltinGen>(Context, TheModule.get(), Builder, structGen.get());
        structGen->setBuiltinGen(builtinGen.get());

        typeExtensions = std::make_unique<TypeExtensions>(Context, TheModule.get(), Builder, structGen.get(), builtinGen.get());
        varGen = std::make_unique<VariableGen>(Context, Builder);
        varGen->setDebugMode(debugMode, TheModule.get());
        mathGen = std::make_unique<MathGen>(Context, Builder);
        mathGen->setModule(TheModule.get());
    }

   private:
    // ── run LLVM passes on the current module at the configured opt level ──
    //
    // Opt levels:
    //   -O0  → no passes. Currently unsafe: codegen emits "loose" IR that
    //          depends on at least the mem2reg/instcombine cleanup to be
    //          executable. Kept for future codegen rewrites.
    //   -O1  → minimal correctness pass pipeline (DEFAULT) — mem2reg + early
    //          CSE + instcombine + simplifycfg + DCE. Fixes the IR patterns
    //          the JIT needs without paying for full inlining/loop-opts/etc.
    //          Roughly 3-5× faster than O2 on short-running programs.
    //   -O2/3→ full LLVM pass pipeline. Slower compile, faster runtime —
    //          worth it for compute-heavy code (`--release`).
    void runOptimizations() {
        if (optLevel <= 0) {
            if (verbose) std::cerr << "[Codegen] skipping optimization passes (-O0)\n";
            return;
        }
        legacy::PassManager PM;
        legacy::FunctionPassManager FPM(TheModule.get());

        if (optLevel == 1) {
            if (verbose) std::cerr << "[Codegen] running minimal O1 passes\n";
            // Order is significant. SROA breaks aggregate allocas into
            // scalar pieces and resolves the i8*↔struct* type mismatches
            // our codegen leaves around. mem2reg promotes the resulting
            // scalar allocas to SSA. instcombine+simplifycfg+DCE clean up.
            // A second instcombine pass after CFG simplification catches
            // dead patterns the first pass exposed.
            FPM.add(createSROAPass());
            FPM.add(createPromoteMemoryToRegisterPass());  // mem2reg
            FPM.add(createEarlyCSEPass(/*UseMemorySSA=*/false));
            FPM.add(createInstructionCombiningPass());     // instcombine
            FPM.add(createCFGSimplificationPass());        // simplifycfg
            FPM.add(createInstructionCombiningPass());     // catch newly-folded
            FPM.add(createDeadCodeEliminationPass());      // dce
            FPM.doInitialization();
            for (auto& F : *TheModule) {
                if (!F.isDeclaration()) FPM.run(F);
            }
            FPM.doFinalization();
            return;
        }

        if (verbose) std::cerr << "[Codegen] running O" << optLevel << " passes\n";
        PassManagerBuilder PMB;
        PMB.OptLevel  = optLevel;
        PMB.SizeLevel = 0;
        PMB.Inliner   = createFunctionInliningPass(PMB.OptLevel, PMB.SizeLevel, false);
        PMB.populateModulePassManager(PM);
        PM.run(*TheModule);
    }

    // ── private: build IR from AST (no optimization, no emit) ──────────────
    void buildIR(const std::vector<std::unique_ptr<Node>>& nodes) {
        if (verbose) std::cerr << "[Codegen] compile() started — " << nodes.size() << " top-level node(s)\n";
        builtinGen->Initialize();

        // --- NEW: Process Top-Level Uses globally ---
        for (const auto& node : nodes) {
            if (auto u = dynamic_cast<UseNode*>(node.get())) handleUse(u);
        }
        // --------------------------------------------

        for (const auto& node : nodes)
            if (auto sn = dynamic_cast<StructNode*>(node.get())) {
                auto& dp = declaredParents[sn->name];
                dp = sn->parents;
                dp.insert(dp.end(), sn->interfaces.begin(), sn->interfaces.end());   // set by Sema
            }
        for (const auto& node : nodes)
            if (auto in = dynamic_cast<InterfaceNode*>(node.get())) {
                interfaceExtends[in->name] = in->extends;
                auto& ms = interfaceMethods[in->name];
                for (const auto& fm : in->methods) {
                    // Parsed as `<Interface>_<method>`, like struct methods.
                    std::string mn = fm->name;
                    if (mn.rfind(in->name + "_", 0) == 0) mn = mn.substr(in->name.size() + 1);
                    ms[mn] = fm->returnType;
                }
            }

        if (verbose) std::cerr << "[Codegen] Pass 1: Registering opaque struct types\n";
        for (const auto& node : nodes) {
            if (auto s = dynamic_cast<StructNode*>(node.get())) {
                if (!StructTypes.count(s->name)) StructTypes[s->name] = StructType::create(Context, s->name);
                if (!s->genericDisplayName.empty())
                    builtinGen->displayNames[s->name] = quirk::displayTypeNames(s->genericDisplayName);
                else if (quirk::typeDisplayNames().count(s->name))
                    builtinGen->displayNames[s->name] = quirk::displayTypeName(s->name);
                if (!s->genericBase.empty())
                    genericSpecs[s->genericBase].push_back(s->name);
            }
        }
        // Built-in Type struct (for self.__class)
        if (!StructTypes.count("Type")) StructTypes["Type"] = StructType::create(Context, "struct.Type");
        // Built-in Callable struct (for lambdas)
        // Body must be { i8*, i8* } (fn ptr + env ptr) — pre-fill before Pass 2 so it is
        // never overwritten from the .quirk field list (emitCallableCall depends on these GEP offsets).
        if (!StructTypes.count("Callable")) StructTypes["Callable"] = StructType::create(Context, "struct.Callable");
        if (StructTypes["Callable"]->isOpaque()) {
            Type* i8PtrTy = Type::getInt8PtrTy(Context);
            StructTypes["Callable"]->setBody({i8PtrTy, i8PtrTy});
            structGen->registerStructLayout("Callable", {"fn", "env"});
        }

        // Pass 1b: Register enum variant lists (body generation deferred
        // to after Pass 3). Delegated to EnumGen — see EnumGen.hpp for
        // the variant-defaulting rule (Int-backed → ordinal index,
        // String-backed / unbacked → variant identifier).
        for (const auto& node : nodes) {
            if (auto* e = dynamic_cast<EnumNode*>(node.get())) {
                enumGen.registerEnum(e);
            }
        }
        // Hand the registry to TypeGen so `define f(l: L)` types `l` as
        // i32 (matching how `L.A` codegens), instead of falling through
        // to the i8* default.
        typeGen->setEnumRegistry(&enumVariants);

        // --- Virtual dispatch pre-scan ---
        // Determine which structs get __type_id (vtable-eligible):
        //   - Has at least one user-defined (non-extern) method with a body
        //   - Does NOT inherit from any all-extern struct (String, List, etc.) or Exception
        // "Callable" and "Type" are built-in special structs, always excluded.
        {
            // Structs whose __init is extern are C-backed (memory layout defined by C runtime).
            // We must NOT add __type_id to those, or the C ABI would break.
            // String, StringIterator, List, Map, Char, etc. all have extern __init.
            std::set<std::string> externOnly = {"Type", "Callable", "Tuple"};
            for (const auto& n : nodes) {
                if (auto f = dynamic_cast<FunctionNode*>(n.get())) {
                    if (!f->cls.empty() && f->isExtern &&
                        f->name == f->cls + "__init") {
                        externOnly.insert(f->cls);
                    }
                }
            }

            // Preliminary hierarchy from AST parents (structHierarchy built during Pass 2)
            std::map<std::string, std::vector<std::string>> astH;
            for (const auto& n : nodes)
                if (auto s = dynamic_cast<StructNode*>(n.get())) astH[s->name] = s->parents;

            // Recursively check: struct is vtable-eligible iff it and all ancestors
            // are not in externOnly and are not "Exception".
            auto eligible = [&](const std::string& name, std::set<std::string>& vis, auto& self) -> bool {
                if (vis.count(name)) return true;
                vis.insert(name);
                if (externOnly.count(name) || name == "Exception") return false;
                auto it = astH.find(name);
                if (it != astH.end())
                    for (const auto& p : it->second)
                        if (!self(p, vis, self)) return false;
                return true;
            };

            for (const auto& n : nodes) {
                if (auto s = dynamic_cast<StructNode*>(n.get())) {
                    std::set<std::string> vis;
                    if (eligible(s->name, vis, eligible)) structGen->markVtableEligible(s->name);
                }
            }

            // Assign unique type IDs (1-based; 0 = no type / extern). Exceptions
            // get one too — not for virtual dispatch (they aren't eligible) but
            // so an untyped exception knows its type: `type(err)` was "Object"
            // and `err.message` on an error handler's parameter failed.
            std::function<bool(const std::string&, int)> isExc = [&](const std::string& name, int depth) -> bool {
                if (name == "Exception") return true;
                if (depth > 32) return false;
                auto it = astH.find(name);
                if (it != astH.end())
                    for (const auto& p : it->second)
                        if (isExc(p, depth + 1)) return true;
                return false;
            };
            int nextId = 1;
            for (const auto& n : nodes)
                if (auto s = dynamic_cast<StructNode*>(n.get()))
                    if (structGen->isVtableEligible(s->name) || (isExc(s->name, 0) && !externOnly.count(s->name)))
                        structGen->registerTypeId(s->name, nextId++);
        }
        // ---------------------------------

        std::unordered_map<std::string, StructNode*> structNodeMap;
        for (const auto& node : nodes)
            if (auto s = dynamic_cast<StructNode*>(node.get())) {
                structNodeMap[s->name] = s;
                structFiles[s->name] = s->filePath;
                if (!relativeFilesRoot.empty()) {
                    std::error_code ec;
                    std::filesystem::path rel = std::filesystem::relative(s->filePath, relativeFilesRoot, ec);
                    std::string r = rel.generic_string();
                    if (!ec && !r.empty() && r.rfind("..", 0) != 0) structFiles[s->name] = r;
                }
                static const std::set<std::string> builtinTypes = {
                    "String", "List", "Map", "Set", "Queue", "Bytes", "Tuple", "Callable", "File", "Any"};
                // Not the built-in types (`Int.parse(...)` names the type).
                bool core = s->moduleName.rfind("typing", 0) == 0 || s->moduleName.rfind("core", 0) == 0;
                if (s->typeParams.empty() && !builtinTypes.count(s->name) && !core)
                    constructibleStructs.insert(s->name);
            }

        // (Auto-infer of struct fields from __init is done in the parser —
        // see Parser.cpp:parseStruct's "Implicit field inference" block.)

        if (verbose) std::cerr << "[Codegen] Pass 2: Filling struct bodies and resolving inheritance\n";
        for (const auto& node : nodes) {
            if (auto s = dynamic_cast<StructNode*>(node.get())) {
                StructType* st = StructTypes[s->name];
                if (!st->isOpaque()) continue;

                if (verbose) std::cerr << "[Codegen]   Filling struct: " << s->name << "\n";

                std::vector<Type*> elementTypes;
                std::vector<std::string> fieldNames;

                auto extractFields = [&](StructNode* sn, std::vector<Type*>& types, std::vector<std::string>& names, auto& extractRef) -> void {
                    for (const std::string& parentName : sn->parents) {
                        auto it = structNodeMap.find(parentName);
                        if (it != structNodeMap.end())
                            extractRef(it->second, types, names, extractRef);
                    }
                    for (const auto& field : sn->fields) {
                        Type* t = typeGen->getLLVMType(field.type);
                        if (t->isStructTy()) t = PointerType::getUnqual(t);
                        types.push_back(t);
                        names.push_back(field.name);
                        structFieldTypes[sn->name][field.name] = field.type;
                    }
                };

                structHierarchy[s->name] = s->parents;
                structGen->setHierarchy(&structHierarchy);
                typeExtensions->setHierarchy(&structHierarchy, &StructTypes);
                extractFields(s, elementTypes, fieldNames, extractFields);

                // Prepend __type_id (i32) as field 0 for vtable-eligible structs.
                // This provides the runtime type tag needed for virtual dispatch.
                if (structGen->isVtableEligible(s->name)) {
                    elementTypes.insert(elementTypes.begin(), Type::getInt32Ty(Context));
                    fieldNames.insert(fieldNames.begin(), "__type_id");
                }

                st->setBody(elementTypes);
                structGen->registerStructLayout(s->name, fieldNames);
            }
        }

        // Fill built-in Type struct body: { String*, String* } for { name, parent }
        if (StructTypes.count("Type") && StructTypes["Type"]->isOpaque() && StructTypes.count("String")) {
            Type* strPtrTy = PointerType::getUnqual(StructTypes["String"]);
            StructTypes["Type"]->setBody({strPtrTy, strPtrTy});
            structGen->registerStructLayout("Type", {"name", "parent"});
        }

        if (verbose) std::cerr << "[Codegen] Pass 3: Declaring function prototypes\n";
        for (const auto& node : nodes) {
            if (auto func = dynamic_cast<FunctionNode*>(node.get())) {
                functionDeclarations[func->name] = func;
                // Also key by linkageName so processCallArgs (which looks up
                // via the LLVM name = linkage name) can find the FunctionNode
                // for default-arg filling on library functions.
                if (!func->linkageName.empty() && func->linkageName != func->name) {
                    functionDeclarations[func->linkageName] = func;
                }
                // Per-struct method registry. Lets the operator-overload
                // dispatch path resolve `List.__add` to its full linkage
                // name (`Core_Collections_List_List___add`) without
                // walking every function in the module. Without this,
                // dispatch fell back to `getFunction("List___add")`
                // (bare struct + dunder) which only matched user
                // structs defined at module root with no package
                // prefix — every stdlib overload silently routed
                // through raw integer add, SIGSEGV-ing on the
                // dereference of List pointers as ints.
                if (!func->cls.empty()) {
                    // Index by the bare dunder/method name (strip the
                    // `<cls>_` prefix that parser preprends to
                    // func->name). e.g. for List's __add, func->name
                    // is "List___add" and func->cls is "List"; we
                    // store it under "___add" so the operator-overload
                    // dispatch can look it up via the opMethods
                    // table directly.
                    std::string raw = func->name;
                    std::string prefix = func->cls + "_";
                    if (raw.rfind(prefix, 0) == 0) raw = raw.substr(prefix.size());
                    structMethodNodes[func->cls][raw] = func;
                }
                if (!func->moduleName.empty() && func->cls.empty()) {
                    // Original PascalCase key (from computeModulePrefix).
                    moduleFunctionIndex[{func->moduleName, func->name}] = func;
                    // ALSO a lowercased key — `use console` aliases to the
                    // lowercase form the user typed, while the parser
                    // computed "Console". Without this second entry the
                    // module-qualified lookup misses and falls through to
                    // bare-name resolution, which picks the wrong function
                    // when two modules share a name (`console.info` vs
                    // `mylib.info`).
                    auto lowered = func->moduleName;
                    for (auto& ch : lowered) ch = (char)std::tolower((unsigned char)ch);
                    if (lowered != func->moduleName)
                        moduleFunctionIndex[{lowered, func->name}] = func;

                    // Module names from file paths end in ".index" for
                    // foo/index.quirk packages, but `use foo` aliases to "foo".
                    // Index under the trimmed form too so the lookup matches.
                    std::string trimmed = func->moduleName;
                    const std::string idx = ".index";
                    if (trimmed.size() > idx.size() &&
                        trimmed.compare(trimmed.size() - idx.size(), idx.size(), idx) == 0) {
                        trimmed = trimmed.substr(0, trimmed.size() - idx.size());
                        moduleFunctionIndex[{trimmed, func->name}] = func;
                        auto trimmedLower = trimmed;
                        for (auto& ch : trimmedLower) ch = (char)std::tolower((unsigned char)ch);
                        if (trimmedLower != trimmed)
                            moduleFunctionIndex[{trimmedLower, func->name}] = func;
                    }
                }

                // --- NEW: Register variadic functions (params declared as ...name: List) ---
                // We check if any parameter name starts with "..." which is how the parser
                // marks spread/variadic parameters (e.g. `...args: List`).
                for (const auto& param : func->parameters) {
                    if (param.isVariadic) {
                        variadicFunctions[func->name] = true;
                        if (verbose) std::cerr << "[Codegen]   Registered variadic function: " << func->name << "\n";
                        break;
                    }
                }
                // --------------------------------------------------------------------------
                
                // Skip Pass 3 registration for `main` and for top-level user
                // functions that would shadow a hard builtin (`print`, `write`,
                // `type`, ...). A function counts as user-toplevel only when
                // `linkageName == name` — module-prefixed library functions
                // (e.g. `Csv_write` for `csv.write`) get a distinct linkage
                // name during parsing and ARE registered, so libraries can
                // freely use builtin-shaped names.
                if (func->name == "main") continue;
                if (builtinGen->isBuiltin(func->name) && func->cls.empty()
                    && func->linkageName == func->name) continue;
                if (verbose) std::cerr << "[Codegen]   Declaring prototype: " << func->name << "\n";
                Type* retTy = typeGen->getFunctionReturnType(func->returnType);
                bool retIsBool = func->isExtern && retTy->isIntegerTy(1);
                // C ABI: Bool return values are int (i32), not i1.
                // Widen i1 return types for extern functions to avoid truncation.
                if (retIsBool) retTy = Type::getInt32Ty(Context);
                std::vector<Type*> argTypes;
                if (!func->cls.empty() && !func->isStatic) {
                    Type* selfTy = typeGen->getLLVMType(func->cls);
                    // C ABI: Bool self is passed as int (i32), not i1.
                    if (func->isExtern && selfTy && selfTy->isIntegerTy(1))
                        selfTy = Type::getInt32Ty(Context);
                    argTypes.push_back(selfTy);
                }
                for (const auto& param : func->parameters) {
                    Type* t = typeGen->getLLVMType(param.type);
                    // C ABI: Bool params are passed as int (i32), not i1.
                    // Widen i1 in extern declarations to match the runtime.
                    if (func->isExtern && t->isIntegerTy(1))
                        t = Type::getInt32Ty(Context);
                    argTypes.push_back(t);
                }
                FunctionType* FT = FunctionType::get(retTy, argTypes, false);

                // --- NEW: LINKAGE NAME INJECTION ---
                std::string llvmName = func->linkageName.empty() ? func->name : func->linkageName;
                Function::Create(FT, Function::ExternalLinkage, llvmName, TheModule.get());
                if (retIsBool) externBoolReturnFunctions.insert(llvmName);

                // --- NEW: Also register variadic functions by their LLVM linkage name ---
                // processCallArgs looks up by func->getName().str() which returns the LLVM
                // name (e.g. "Core_String_String_format"), not the Quirk name ("format").
                // Both must be in the map for the lookup on line 556 to work correctly.
                if (variadicFunctions.count(func->name) && !llvmName.empty() && llvmName != func->name) {
                    variadicFunctions[llvmName] = true;
                    if (verbose) std::cerr << "[Codegen]   Registered variadic LLVM name: " << llvmName << "\n";
                }
                // ------------------------------------------------------------------------

                // Populate structInitMap so StructGen can find renamed extern __init.
                // e.g. String__init in libs/core/string.quirk -> "Core_String_String___init"
                if (func->isExtern && !func->cls.empty() &&
                    func->name == func->cls + "__init") {
                    structGen->registerStructInit(func->cls, llvmName);
                }
            }
        }

        // --- Post-Pass-3: Virtual dispatch setup ---
        // Build the override map for type-switch dispatch — for each
        // user-defined method on a vtable-eligible struct, record the
        // chain of ancestor types that also define it. StructGen owns
        // the resulting map and exposes it via `getOverrides(parent,
        // method)` at the dispatch site. Type IDs were already
        // registered in the Pass-1c eligibility pre-scan.
        {
            auto methodSuffix = [](const std::string& fn, const std::string& cls) -> std::string {
                if (fn.size() <= cls.size()) return "";
                std::string s = fn.substr(cls.size());
                // "__init", "__str", etc.: suffix starts with "__"
                if (s.size() >= 2 && s[0] == '_' && s[1] == '_') return s;
                // regular methods: "ClassName_method" → strip the leading "_"
                if (!s.empty() && s[0] == '_') return s.substr(1);
                return "";
            };

            for (const auto& [funcName, funcNode] : functionDeclarations) {
                const std::string& cls = funcNode->cls;
                if (cls.empty() || !structGen->isVtableEligible(cls) || funcNode->isExtern) continue;
                std::string rawMethod = methodSuffix(funcName, cls);
                if (rawMethod.empty()) continue;

                auto checkAncestor = [&](const std::string& parent, auto& self) -> void {
                    if (!structGen->isVtableEligible(parent)) return;
                    std::string parentFn = (rawMethod.size() >= 2 && rawMethod[0] == '_' && rawMethod[1] == '_')
                        ? parent + rawMethod
                        : parent + "_" + rawMethod;
                    if (functionDeclarations.count(parentFn))
                        structGen->recordOverride(parent, rawMethod, cls, structGen->getTypeId(cls));
                    auto hit = structHierarchy.find(parent);
                    if (hit != structHierarchy.end())
                        for (const auto& gp : hit->second) self(gp, self);
                };

                auto hit = structHierarchy.find(cls);
                if (hit != structHierarchy.end())
                    for (const auto& parent : hit->second) checkAncestor(parent, checkAncestor);
            }
        }
        // -------------------------------------------

        // Pass 3b: Per-enum LLVM emission — packed value/name globals,
        // the `__<Enum>_name` C string, and the `__<Enum>_str(i32)`
        // helper that maps ordinal → variant-name String*. All
        // delegated to EnumGen; runs after Pass 3 so String's body
        // and __init prototype are both declared.
        {
            // Ensure make_String is declared (external runtime helper i8*->i8*)
            Function* makeStrFn = TheModule->getFunction("make_String");
            if (!makeStrFn) {
                FunctionType* mkFT = FunctionType::get(
                    Type::getInt8PtrTy(Context), {Type::getInt8PtrTy(Context)}, false);
                makeStrFn = Function::Create(mkFT, Function::ExternalLinkage, "make_String", TheModule.get());
            }
            Type* strPtrTy = StructTypes.count("String")
                ? (Type*)PointerType::getUnqual(StructTypes["String"])
                : (Type*)Type::getInt8PtrTy(Context);

            enumGen.emitStrFns(nodes, FunctionCallee(makeStrFn), strPtrTy);
            enumGen.emitGlobals();
        }

        // We used to compile non-main function bodies (Pass 4) *before* main,
        // but that left top-level `counter := 0` style declarations invisible
        // to those bodies — the global wasn't registered yet. Emitting main
        // first lets it create the GlobalVariables (via `inModuleScope` in
        // handleVarDecl) so subsequent function bodies see them through
        // varGen's globalVars fallback. `clear()` preserves globalVars.

        FunctionType* mainType = FunctionType::get(
            Type::getInt32Ty(Context),
            {Type::getInt32Ty(Context), Type::getInt8PtrTy(Context)->getPointerTo()},
            false
        );
        Function* mainFunc = Function::Create(mainType, Function::ExternalLinkage, "main", TheModule.get());
        Builder.SetInsertPoint(BasicBlock::Create(Context, "entry", mainFunc));

        if (verbose) std::cerr << "[Codegen] Pass 4: Compiling 'main' body (creates module globals first)\n";
        varGen->clear();
        // varEnumTypes tracks `s := SomeEnum(...)` bindings so `s.value`
        // codegens via the enum-accessor path. Clearing alongside
        // varGen avoids leaks across function boundaries — e.g. a
        // top-level `s := Status(404)` from one user file used to
        // make `s.value` in a library helper (Option.unwrap_or's
        // `case Some as s => return s.value`) route into
        // quirk_enum_value_int with a Some* receiver and crash IR.
        varEnumTypes.clear();  // avoid variable table leaking from last compiled function into main
        Value* argc = mainFunc->getArg(0);
        Value* argv = mainFunc->getArg(1);
        
        FunctionCallee runtimeInit = TheModule->getOrInsertFunction("QuirkRuntime_init", 
            FunctionType::get(Type::getVoidTy(Context), {Type::getInt32Ty(Context), Type::getInt8PtrTy(Context)->getPointerTo()}, false));
            
        CallInst* initCall = Builder.CreateCall(runtimeInit, {argc, argv});

        // `sys.version()`: the compiler that built this program (the runtime
        // library itself is built separately and doesn't know).
        if (!quirkVersion.empty()) {
            FunctionCallee setVer = TheModule->getOrInsertFunction("quirk_set_version",
                FunctionType::get(Type::getVoidTy(Context), {Type::getInt8PtrTy(Context)}, false));
            Builder.CreateCall(setVer, {Builder.CreateGlobalStringPtr(quirkVersion)});
        }

        // Register each user struct's header type id with its name and
        // `__str`, so untyped runtime code (printing a List of structs,
        // `type(x)` on an Any, ==) can identify and print struct values.
        {
            Type* i8p = Type::getInt8PtrTy(Context);
            FunctionCallee regFn = TheModule->getOrInsertFunction("quirk_register_type",
                FunctionType::get(Type::getVoidTy(Context), {Type::getInt32Ty(Context), i8p, i8p}, false));
            for (const auto& [sname, sid] : structGen->typeIds()) {
                if (!StructTypes.count(sname) || StructTypes[sname]->isOpaque()) continue;
                Value* strFn = ConstantPointerNull::get(cast<PointerType>(i8p));
                if (Function* f = structGen->findStaticStrFunction(sname))
                    if (f->arg_size() == 1 && f->getReturnType()->isPointerTy())
                        strFn = Builder.CreateBitCast(f, i8p);
                std::string shown = builtinGen->displayNames.count(sname)
                    ? builtinGen->displayNames[sname] : sname;
                // type() gives the name as written — `Button`, not
                // `ui.Button` — so library code comparing type(x) == "Name"
                // keeps working when a program defines its own Name
                // (messages and repr still say ui.Button).
                if (quirk::typeDisplayNames().count(sname) ||
                    quirk::typeDisplayNames().count(sname.substr(0, sname.find("__")))) {
                    shown = quirk::withoutModule(shown);
                }
                Builder.CreateCall(regFn, {
                    ConstantInt::get(Type::getInt32Ty(Context), structGen->objectTypeId(sname)),
                    Builder.CreateGlobalStringPtr(shown), strFn});
            }
            // Each struct's ancestors (its parents and theirs: the structs'
            // type ids, the interfaces' names), so `circle is Shape` and
            // `dog is Named` hold (quirk_is_struct, Quirk_isinstance).
            {
                FunctionCallee ancFn = TheModule->getOrInsertFunction("quirk_register_ancestors",
                    FunctionType::get(Type::getVoidTy(Context), {Type::getInt32Ty(Context), i8p, i8p}, false));
                // A generic's specialization (Box__Int) is its plain name too:
                // `Box(3) is Box`.
                std::map<std::string, std::string> specOrigin;
                for (const auto& [base, specs] : genericSpecs)
                    for (const auto& sp : specs) specOrigin[sp] = base;
                for (const auto& [sname, sid] : structGen->typeIds()) {
                    if (!StructTypes.count(sname) || StructTypes[sname]->isOpaque()) continue;
                    // (declaredParents: the struct parents and the interfaces;
                    // interfaceExtends: an interface's own)
                    auto parentsOf = [&](const std::string& n) {
                        std::vector<std::string> out;
                        for (auto* m : {&declaredParents, &structHierarchy, &interfaceExtends}) {
                            auto f = m->find(n);
                            if (f != m->end()) out.insert(out.end(), f->second.begin(), f->second.end());
                        }
                        if (auto o = specOrigin.find(n); o != specOrigin.end()) out.push_back(o->second);
                        return out;
                    };
                    std::vector<std::string> todo = parentsOf(sname);
                    if (todo.empty()) continue;
                    std::set<std::string> seen;
                    std::string list, names;
                    while (!todo.empty()) {
                        std::string p = todo.back();
                        todo.pop_back();
                        size_t dot = p.rfind('.');
                        std::string key = dot == std::string::npos ? p : p.substr(dot + 1);
                        if (!seen.insert(key).second) continue;
                        if (structGen->typeIds().count(key))
                            list += (list.empty() ? "" : ",") + std::to_string(structGen->objectTypeId(key));
                        else                                   // (an interface: by its name)
                            names += (names.empty() ? "" : ",") + (quirk::typeDisplayNames().count(key)
                                ? quirk::withoutModule(quirk::typeDisplayNames()[key]) : key);
                        for (const auto& q : parentsOf(key)) todo.push_back(q);
                    }
                    if (list.empty() && names.empty()) continue;
                    Builder.CreateCall(ancFn, {
                        ConstantInt::get(Type::getInt32Ty(Context), structGen->objectTypeId(sname)),
                        Builder.CreateGlobalStringPtr(list), Builder.CreateGlobalStringPtr(names)});
                }
            }
            // Fields and methods by name, for run-time reflection.
            // Plus a constructor (by type name) and the declaring file.
            FunctionCallee reflFn = TheModule->getOrInsertFunction("quirk_register_reflect",
                FunctionType::get(Type::getVoidTy(Context), {Type::getInt32Ty(Context), i8p, i8p, i8p, i8p, i8p}, false));
            for (const auto& [sname, sid] : structGen->typeIds()) {
                std::string fields, methods;
                Function* rf = emitReflectFunction(sname, fields, methods);
                if (!rf) continue;
                Value* ctor = ConstantPointerNull::get(cast<PointerType>(i8p));
                if (constructibleStructs.count(sname))
                    if (Function* ct = getOrCreateConstructorThunk(sname)) ctor = Builder.CreateBitCast(ct, i8p);
                std::string file = structFiles.count(sname) ? structFiles[sname] : "";
                Builder.CreateCall(reflFn, {
                    ConstantInt::get(Type::getInt32Ty(Context), structGen->objectTypeId(sname)),
                    Builder.CreateBitCast(rf, i8p),
                    Builder.CreateGlobalStringPtr(fields), Builder.CreateGlobalStringPtr(methods),
                    ctor, Builder.CreateGlobalStringPtr(file)});
            }
        }

        // --- Push 'main' to the shadow stack ---
        // Locate the user's entry-file path so the frame carries a real path
        // (not the literal "main"). Without this the VSCode debugger tries
        // to open a phantom file called "main" when it shows the stack frame.
        std::string mainFile;
        for (const auto& n : nodes) {
            if (auto fn = dynamic_cast<FunctionNode*>(n.get())) {
                if (fn->name == "main" && !fn->filePath.empty()) {
                    mainFile = fn->filePath;
                    break;
                }
            }
        }
        // Scripts with no explicit main(): the entry file. The first node
        // with a path is usually a stdlib import (the traceback's `main`
        // frame used to name packages/typing/collections/list.quirk).
        if (mainFile.empty()) mainFile = entryFile;
        if (mainFile.empty()) {
            // Fall back to the first user node with a path — covers scripts
            // with no explicit main() (top-level code only).
            for (const auto& n : nodes) {
                if (!n->filePath.empty()) { mainFile = n->filePath; break; }
            }
        }
        if (mainFile.empty()) mainFile = "main";  // last-resort sentinel

        Value* mainFuncName = Builder.CreateGlobalStringPtr("main");
        Value* mainFileName = Builder.CreateGlobalStringPtr(mainFile);
        curLineSlot = Builder.CreateCall(pushFrameLFn(), {mainFuncName, mainFileName,
            ConstantInt::get(Type::getInt32Ty(Context), 0)}, "main_line");
        curLineFile = mainFile;
        // ---------------------------------------------
        
        {
            // `s = s + e` in main / top-level code of the entry file. (A
            // library's module globals can be read from other modules
            // without going through the flag, so they're left out.)
            std::set<std::string> appends;
            std::vector<std::unique_ptr<Node>> none;
            for (const auto& node : nodes) {
                if (auto func = dynamic_cast<FunctionNode*>(node.get())) {
                    if (func->name == "main" && func->cls.empty()) collectStringAppends(func->body, appends);
                    continue;
                }
                if (node->filePath.empty() || canonPath(node->filePath) != canonPath(entryFile)) continue;
                if (dynamic_cast<StructNode*>(node.get()) || dynamic_cast<InterfaceNode*>(node.get())) continue;
                // A top-level statement: scan it as a one-statement body.
                std::vector<std::unique_ptr<Node>> one;
                one.emplace_back(node.get());
                collectStringAppends(one, appends);
                one[0].release();
            }
            if (!appends.empty() && !entryFile.empty()) setupStringAppendFlags(appends, mainFunc, true);
        }
        for (const auto& node : nodes) {
            if (!node->filePath.empty()) currentFilePath = node->filePath;
            varGen->currentFile = currentFilePath;       // (its module's globals: its names')
            if (auto func = dynamic_cast<FunctionNode*>(node.get())) {
                // Only the entry file's `main` is the program: an imported
                // module's `main` (a demo, or an app's, when its tests import
                // it) used to run too, before the program's own — a server's
                // main never returned.
                if (func->name == "main" && func->cls.empty() &&
                    (entryFile.empty() || func->filePath.empty() ||
                     canonPath(func->filePath) == canonPath(entryFile))) {
                    for (const auto& stmt : func->body) handleStatement(stmt.get(), mainFunc);
                }
            } else if (!dynamic_cast<StructNode*>(node.get()) && !dynamic_cast<FunctionNode*>(node.get()) &&
                       !dynamic_cast<TypeAliasNode*>(node.get()) &&
                       !dynamic_cast<InterfaceNode*>(node.get())) {
                // Free top-level statements are emitted into main's prologue
                // and treated as module-scope: a top-level VarDecl becomes a
                // GlobalVariable so other functions see the same storage.
                inModuleScope = true;
                handleStatement(node.get(), mainFunc);
                inModuleScope = false;
            }
        }

        // Pop 'main' from the shadow stack and emit fallthrough return, but only if
        // the current block doesn't already have a terminator (explicit return 0 already
        // popped the frame and emitted ret via ReturnNode handling).
        if (!Builder.GetInsertBlock()->getTerminator()) {
            Builder.CreateCall(TheModule->getOrInsertFunction("quirk_tasks_main_done", Type::getVoidTy(Context)));
            FunctionCallee popFrame = TheModule->getOrInsertFunction("quirk_pop_frame", Type::getVoidTy(Context));
            Builder.CreateCall(popFrame);
            Builder.CreateRet(ConstantInt::get(Type::getInt32Ty(Context), 0));
        }

        // Pass 5: compile non-main function bodies LAST. By now main has run
        // through any top-level VarDecls and registered the resulting
        // GlobalVariables with varGen, so these bodies can resolve module-
        // scope names via the globals fallback.
        if (verbose) std::cerr << "[Codegen] Pass 5: Compiling non-main function bodies\n";
        for (const auto& node : nodes) {
            if (!node->filePath.empty()) currentFilePath = node->filePath;
            if (auto func = dynamic_cast<FunctionNode*>(node.get())) {
                if (func->name != "main") compileFunction(func);
            }
        }

        // Module globals (top-level `x := ...`) live in memory the collector
        // doesn't scan — JIT-allocated sections — so an object only a global
        // held was freed by the next collection (a top-level String or
        // struct read back as garbage once the program allocated enough).
        // Hand every mutable global that can hold a pointer to the runtime
        // right after QuirkRuntime_init; it registers them as GC roots.
        registerGlobalRoots(initCall);

        if (verbose) std::cerr << "[Codegen] buildIR() done\n";
    }

    static bool typeHoldsPointer(Type* t) {
        if (t->isPointerTy()) return true;
        if (auto* st = dyn_cast<StructType>(t)) {
            for (Type* e : st->elements()) if (typeHoldsPointer(e)) return true;
            return false;
        }
        if (auto* at = dyn_cast<ArrayType>(t)) return typeHoldsPointer(at->getElementType());
        return false;
    }

    void registerGlobalRoots(CallInst* initCall) {
        if (!initCall) return;
        Type* i8p = Type::getInt8PtrTy(Context);
        Type* i64 = Type::getInt64Ty(Context);
        IRBuilder<> B(initCall->getNextNode());
        FunctionCallee addRoot = TheModule->getOrInsertFunction("quirk_gc_root",
            FunctionType::get(Type::getVoidTy(Context), {i8p, i64}, false));
        const DataLayout& DL = TheModule->getDataLayout();
        int n = 0;
        for (GlobalVariable& g : TheModule->globals()) {
            if (g.isDeclaration() || g.isConstant()) continue;
            Type* vt = g.getValueType();
            if (!typeHoldsPointer(vt)) continue;
            uint64_t size = DL.getTypeAllocSize(vt);
            if (size == 0) continue;
            B.CreateCall(addRoot, {B.CreateBitCast(&g, i8p), ConstantInt::get(i64, size)});
            n++;
        }
        if (n > 0)
            B.CreateCall(TheModule->getOrInsertFunction("quirk_gc_roots_done",
                FunctionType::get(Type::getVoidTy(Context), false)));
    }

   public:
    // Compile to IR file (used by --emit-ir and --compile-only)
    void compile(const std::vector<std::unique_ptr<Node>>& nodes, raw_ostream& out = errs()) {
        buildIR(nodes);
        if (!debugMode) quirk::sinkLineStores(*TheModule);   // LineStorePass.hpp
        runOptimizations();
        if (verbose) std::cerr << "[Codegen] emitting IR\n";
        TheModule->print(out, nullptr);
    }

    // Build + optimize, then transfer module ownership to the caller (for JIT use).
    // The codegen object must not be used after this call.
    std::pair<std::unique_ptr<Module>, std::unique_ptr<LLVMContext>>
    compileAndRelease(const std::vector<std::unique_ptr<Node>>& nodes) {
        buildIR(nodes);
        if (!debugMode) quirk::sinkLineStores(*TheModule);   // LineStorePass.hpp
        runOptimizations();
        return { std::move(TheModule), std::move(pCtx) };
    }

    void compileFunction(FunctionNode* node) {
        // Its file's module globals are what its names mean (one compiled
        // in the middle of another's — a nested function — gives it back).
        struct FileRestore {
            std::string& file; std::string was;
            ~FileRestore() { file = was; }
        } fileRestore{varGen->currentFile, varGen->currentFile};
        if (!node->filePath.empty()) varGen->currentFile = node->filePath;
        auto flow = flowGen->enterFunction();
        compileFunctionBody(node);
        flowGen->leaveFunction(flow);
    }

    void compileFunctionBody(FunctionNode* node) {
        // A nested function / method compiled mid-body must not leave its
        // line slot behind for the enclosing function's remaining statements.
        struct LineSlotRestore {
            Value*& slot; std::string& file; Value* s; std::string f;
            ~LineSlotRestore() { slot = s; file = f; }
        } lineSlotRestore{curLineSlot, curLineFile, curLineSlot, curLineFile};
        std::string prevClass = currentCodegenClass;
        currentCodegenClass = node->cls;

        // --- NEW: LINKAGE NAME LOOKUP ---
        std::string llvmName = node->linkageName.empty() ? node->name : node->linkageName;
        if (verbose) {
            std::cerr << "[Codegen] compileFunction: " << node->name;
            if (!node->cls.empty()) std::cerr << " (class: " << node->cls << ")";
            std::cerr << " -> LLVM name: " << llvmName << "\n";
        }
        Function* F = TheModule->getFunction(llvmName);
        
        if (!F || node->isExtern) {
            if (verbose) std::cerr << "[Codegen]   Skipping (extern or not found in module)\n";
            currentCodegenClass = prevClass;
            return;
        }

        BasicBlock* prevBB = Builder.GetInsertBlock();
        BasicBlock* BB = BasicBlock::Create(Context, "entry", F);
        Builder.SetInsertPoint(BB);

        varGen->clear();
        // varEnumTypes tracks `s := SomeEnum(...)` bindings so `s.value`
        // codegens via the enum-accessor path. Clearing alongside
        // varGen avoids leaks across function boundaries — e.g. a
        // top-level `s := Status(404)` from one user file used to
        // make `s.value` in a library helper (Option.unwrap_or's
        // `case Some as s => return s.value`) route into
        // quirk_enum_value_int with a Some* receiver and crash IR.
        varEnumTypes.clear();

        // Push the shadow frame BEFORE binding parameters so that any
        // Debug_register_local calls emitted by defineArgument see the
        // correct frame depth (this function's, not the caller's). The
        // matching pop happens at function exit; pushing earlier within the
        // same body doesn't change pop balance.
        curLineSlot = nullptr;
        curLineFile.clear();
        if (!node->isDecoratorWrapper) {
            Value* funcNameVal = Builder.CreateGlobalStringPtr(frameName(node));
            // Prefer the AST node's filePath (the actual source path) over
            // moduleName (a logical name like "math"). DAP clients open
            // frames by clicking the source link; a bare module name fails
            // the file-exists check in the IDE.
            std::string fnFile = !node->filePath.empty() ? node->filePath : node->moduleName;
            if (!node->filePath.empty()) fnFile = canonPath(node->filePath);
            Value* fileNameVal = Builder.CreateGlobalStringPtr(fnFile);
            Value* lineNumVal  = ConstantInt::get(Type::getInt32Ty(Context), node->line);
            curLineSlot = Builder.CreateCall(pushFrameLFn(), {funcNameVal, fileNameVal, lineNumVal}, "line_slot");
            curLineFile = fnFile;
        }

        size_t paramIdx = 0;
        auto argIt = F->arg_begin();

        if (!node->cls.empty() && !node->isStatic) {
            llvm::Argument* selfArg = &*argIt++;
            selfArg->setName("self");
            varGen->defineArgument("self", selfArg);
        }

        varInterfaceTypes.clear();
        varListOfInterface.clear();
        functionAliasVars.clear();
        for (; argIt != F->arg_end(); ++argIt) {
            if (paramIdx >= node->parameters.size()) break;
            const Parameter& param = node->parameters[paramIdx++];
            std::string argName = param.name;
            argIt->setName(argName);
            varGen->defineArgument(argName, &*argIt);
            if (interfaceMethods.count(param.type)) varInterfaceTypes[argName] = param.type;
        }

        // --- where clause guard ---
        if (node->whereClause) {
            Value* cond = handleExpression(node->whereClause.get());
            if (cond) {
                Value* condBool;
                if (cond->getType()->isIntegerTy(1))
                    condBool = cond;
                else if (cond->getType()->isIntegerTy())
                    condBool = Builder.CreateICmpNE(cond, ConstantInt::get(cond->getType(), 0), "where_cond");
                else
                    condBool = cond;

                BasicBlock* failBB = BasicBlock::Create(Context, "where_fail", F);
                BasicBlock* passBB = BasicBlock::Create(Context, "where_pass", F);
                Builder.CreateCondBr(condBool, passBB, failBB);

                Builder.SetInsertPoint(failBB);
                // Throw WhereConditionError — same sequence as generateThrow
                std::string errMsg = "where clause violated in '" + node->name + "'";
                Value* rawMsg = Builder.CreateGlobalStringPtr(errMsg);
                std::vector<Value*> msgArgs = {rawMsg};
                Value* strObj = structGen->allocateAndInit("String", msgArgs);
                std::vector<Value*> excArgs = {strObj};
                Value* excObj = structGen->allocateAndInit("WhereConditionError", excArgs);

                if (StructTypes.count("Exception")) {
                    Type* baseExcTy = PointerType::getUnqual(StructTypes["Exception"]);
                    Value* baseExc  = Builder.CreateBitCast(excObj, baseExcTy);
                    Value* filePtr  = Builder.CreateStructGEP(StructTypes["Exception"], baseExc, 2);
                    Value* rawFile  = Builder.CreateGlobalStringPtr(node->moduleName.empty() ? "unknown" : node->moduleName);
                    std::vector<Value*> fileArgs = {rawFile};
                    Builder.CreateStore(structGen->allocateAndInit("String", fileArgs), filePtr);
                    Value* calleePtr = Builder.CreateStructGEP(StructTypes["Exception"], baseExc, 4);
                    Value* rawCallee = Builder.CreateGlobalStringPtr(node->name);
                    std::vector<Value*> calleeArgs = {rawCallee};
                    Builder.CreateStore(structGen->allocateAndInit("String", calleeArgs), calleePtr);
                }

                Value* rawExc = Builder.CreateBitCast(excObj, Type::getInt8PtrTy(Context));
                FunctionCallee captureFn = TheModule->getOrInsertFunction(
                    "quirk_capture_traceback",
                    FunctionType::get(Type::getVoidTy(Context), {Type::getInt8PtrTy(Context)}, false));
                Builder.CreateCall(captureFn, {rawExc});
                Builder.CreateCall(TheModule->getFunction("quirk_set_exception"), {rawExc});

                Value* depth    = Builder.CreateCall(TheModule->getFunction("quirk_get_try_depth"));
                Value* hasCatch = Builder.CreateICmpSGE(depth, ConstantInt::get(Type::getInt32Ty(Context), 0));
                BasicBlock* jumpBB  = BasicBlock::Create(Context, "where_longjmp", F);
                BasicBlock* crashBB = BasicBlock::Create(Context, "where_crash",   F);
                Builder.CreateCondBr(hasCatch, jumpBB, crashBB);

                Builder.SetInsertPoint(jumpBB);
                Value* activeBuf = Builder.CreateCall(TheModule->getFunction("quirk_get_current_jmp_buf"));
                Builder.CreateCall(TheModule->getFunction("quirk_pop_try"));
                Builder.CreateCall(TheModule->getFunction("longjmp"),
                                   {activeBuf, ConstantInt::get(Type::getInt32Ty(Context), 1)});
                Builder.CreateUnreachable();

                Builder.SetInsertPoint(crashBB);
                flowGen->emitUnhandledException(StructTypes);

                Builder.SetInsertPoint(passBB);
            }
        }
        // ---------------------------------

        // ── Decorator wrapper: lazy-init + cached dispatch ───────────────────
        // For `@dec define foo(args) {...}`, the parser produced this wrapper
        // function with `isDecoratorWrapper = true` and stashed the chain
        // expression (`dec(foo__inner__)`) in `decoratorChainExpr`. Emit:
        //
        //   @foo__wrapper = internal global Callable* null
        //
        //   define foo(args):
        //     entry:
        //       %cached = load Callable*, @foo__wrapper
        //       %null   = icmp eq Callable* %cached, null
        //       br %null, label %init, label %ready
        //     init:
        //       %fresh = <evaluate decoratorChainExpr — yields Callable*>
        //       store %fresh, @foo__wrapper
        //       br label %ready
        //     ready:
        //       %wrapper = load Callable*, @foo__wrapper
        //       <boxed args>
        //       %raw = call %wrapper(boxed args...)
        //       <unbox %raw to returnType>
        //       ret <result>
        //
        // The chain runs exactly once over the program's lifetime — captures
        // in stateful decorators (`@cached`, `@retry`) persist across calls.
        if (node->isDecoratorWrapper && node->decoratorChainExpr) {
            StructType* callableTy = StructTypes["Callable"];
            Type* callablePtrTy   = PointerType::getUnqual(callableTy);
            Type* i8PtrTy         = Type::getInt8PtrTy(Context);

            // Module-internal global, one per wrapper. Name keyed on the
            // function so collisions can't happen across files.
            std::string gName = "__qd_wrap_" + (node->linkageName.empty() ? node->name : node->linkageName);
            GlobalVariable* gv = TheModule->getNamedGlobal(gName);
            if (!gv) {
                gv = new GlobalVariable(*TheModule, callablePtrTy, /*isConstant=*/false,
                                        GlobalValue::InternalLinkage,
                                        ConstantPointerNull::get(cast<PointerType>(callablePtrTy)),
                                        gName);
            }

            BasicBlock* initBB  = BasicBlock::Create(Context, "dec_init",  F);
            BasicBlock* readyBB = BasicBlock::Create(Context, "dec_ready", F);

            // Entry block — branch on cache state.
            Value* cached = Builder.CreateLoad(callablePtrTy, gv, "dec_cached");
            Value* isNull = Builder.CreateICmpEQ(cached,
                ConstantPointerNull::get(cast<PointerType>(callablePtrTy)), "dec_uninit");
            Builder.CreateCondBr(isNull, initBB, readyBB);

            // Init block — evaluate the decorator chain once and cache.
            Builder.SetInsertPoint(initBB);
            Value* freshCallable = handleExpression(node->decoratorChainExpr.get());
            if (!freshCallable) {
                fatalError("decorator chain produced no value for '" + node->name + "'",
                           node->line, node->col);
            }
            // The chain's outermost value might come back as i8* (when the
            // final decorator returns a Callable through the Callable ABI).
            // Cast back to Callable* before storing.
            if (freshCallable->getType() == i8PtrTy) {
                freshCallable = Builder.CreateBitCast(freshCallable, callablePtrTy, "dec_cast");
            }
            Builder.CreateStore(freshCallable, gv);
            Builder.CreateBr(readyBB);

            // Ready block — dispatch through the cached wrapper.
            Builder.SetInsertPoint(readyBB);
            Value* wrapper = Builder.CreateLoad(callablePtrTy, gv, "dec_wrapper");
            std::vector<Value*> argVals;
            for (auto& p : node->parameters) {
                if (Value* v = varGen->resolveVariable(p.name)) argVals.push_back(v);
            }
            Value* raw = emitCallableCall(wrapper, argVals);

            // Unbox the i8* result back to whatever the wrapper claims to
            // return. Same policy as the in-line Callable-variable dispatch.
            // No pop_frame here — we skipped the wrapper's push, so the
            // shadow-stack is unchanged across this dispatcher.
            Value* unboxed = raw;
            const std::string& rt = node->returnType;
            if (rt == "void") {
                Builder.CreateRetVoid();
                currentCodegenClass = prevClass;
                if (prevBB) Builder.SetInsertPoint(prevBB);
                return;
            }
            if (rt == "Int" || rt == "Int32") {
                // The wrapped Callable returns i8*; the user-declared
                // return type is Int. Two encodings can show up:
                //   - Legacy tagged int (PtrToInt round-trips)
                //   - Any* heap-box (PtrToInt would return the pointer
                //     address, not the int — e.g. a nonlocal Int
                //     captured in the wrapped closure leaks as
                //     `(int32)(uintptr_t)Any*`).
                // decodeUntypedInt handles both.
                unboxed = quirk::decodeUntypedInt(Context, TheModule.get(), Builder, raw);
                if (rt == "Int32") unboxed = Builder.CreateTrunc(unboxed, Type::getInt32Ty(Context));
            } else if (rt == "Bool") {
                unboxed = Builder.CreateICmpNE(raw,
                    ConstantPointerNull::get(cast<PointerType>(raw->getType())), "dec_bool");
            } else if (rt == "Double" || rt == "Float") {
                Type* i8p = Type::getInt8PtrTy(Context);
                FunctionCallee toDbl = TheModule->getOrInsertFunction(
                    "quirk_opaque_to_double", Type::getDoubleTy(Context), i8p);
                unboxed = Builder.CreateCall(toDbl, {raw}, "dec_dbl");
            } else if (!rt.empty() && StructTypes.count(rt)) {
                unboxed = Builder.CreateBitCast(raw,
                    PointerType::getUnqual(StructTypes[rt]), "dec_struct");
            }
            Builder.CreateRet(unboxed);

            currentCodegenClass = prevClass;
            if (prevBB) Builder.SetInsertPoint(prevBB);
            return;
        }

        {
            std::set<std::string> appends;
            collectStringAppends(node->body, appends);
            if (!appends.empty()) setupStringAppendFlags(appends, F, false);
        }
        for (const auto& stmt : node->body) {
            handleStatement(stmt.get(), F);
        }

        // --- NEW: INJECT SHADOW STACK POP ON IMPLICIT RETURN ---
        if (!Builder.GetInsertBlock()->getTerminator()) {
            // Auto-stamp self.type for Exception __init methods.
            // Since __init is compiled once per struct, currentCodegenClass is the
            // ACTUAL subclass (e.g. "TypeError") — not the parent.  This ensures
            // that calling super().__init() doesn't silently overwrite the type.
            bool isInitMethod = !node->cls.empty() && node->name == node->cls + "__init";
            if (isInitMethod && StructTypes.count("Exception") && StructTypes.count("String")) {
                auto inheritsException = [&](const std::string& c, auto& self) -> bool {
                    if (c == "Exception") return true;
                    auto it = structHierarchy.find(c);
                    if (it != structHierarchy.end())
                        for (const auto& p : it->second)
                            if (self(p, self)) return true;
                    return false;
                };
                if (inheritsException(node->cls, inheritsException)) {
                    Value* selfVal = &*F->arg_begin();
                    Value* excPtr  = Builder.CreateBitCast(selfVal, PointerType::getUnqual(StructTypes["Exception"]));
                    Value* typeFieldPtr = Builder.CreateStructGEP(StructTypes["Exception"], excPtr, 0);
                    Value* rawPtr  = Builder.CreateGlobalStringPtr(currentCodegenClass);
                    Value* strObj  = structGen->allocateAndInit("String", std::vector<Value*>{rawPtr});
                    Builder.CreateStore(strObj, typeFieldPtr);
                }
            }

            FunctionCallee popFrame = TheModule->getOrInsertFunction("quirk_pop_frame", Type::getVoidTy(Context));
            Builder.CreateCall(popFrame);

            Type* retTy = F->getReturnType();
            if (retTy->isVoidTy())
                Builder.CreateRetVoid();
            else if (retTy->isIntegerTy())
                Builder.CreateRet(ConstantInt::get(retTy, 0));
            else
                Builder.CreateRet(UndefValue::get(retTy));
        }
        // -------------------------------------------------------

        if (prevBB) Builder.SetInsertPoint(prevBB);
        currentCodegenClass = prevClass;
    }

    // A code point as UTF-8 (one up to 0x10FFFF, not a lone surrogate: false).
    static bool appendUtf8(std::string& out, unsigned long cp) {
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        if (cp < 0x80) {
            out += (char)cp;
        } else if (cp < 0x800) {
            out += (char)(0xC0 | (cp >> 6));
            out += (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += (char)(0xE0 | (cp >> 12));
            out += (char)(0x80 | ((cp >> 6) & 0x3F));
            out += (char)(0x80 | (cp & 0x3F));
        } else {
            out += (char)(0xF0 | (cp >> 18));
            out += (char)(0x80 | ((cp >> 12) & 0x3F));
            out += (char)(0x80 | ((cp >> 6) & 0x3F));
            out += (char)(0x80 | (cp & 0x3F));
        }
        return true;
    }

    // `n` hex digits of `raw` at `at` as a number (-1: not that many there).
    static long hexAt(const std::string& raw, size_t at, size_t n) {
        if (at + n > raw.size()) return -1;
        long v = 0;
        for (size_t k = 0; k < n; k++) {
            char c = raw[at + k];
            int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
            if (d < 0) return -1;
            v = v * 16 + d;
        }
        return v;
    }

    // `\u` at `i` (raw[i] == '\\', raw[i+1] == 'u' or 'U'): its character
    // appended, the index of its last char returned; 0 when it isn't one
    // (kept as written). \uXXXX (a surrogate pair: \uD83D\uDE00 -> one
    // character), \u{X...} (1 to 6 digits), \UXXXXXXXX.
    static size_t unicodeEscape(const std::string& raw, size_t i, std::string& res) {
        if (raw[i + 1] == 'U') {
            long cp = hexAt(raw, i + 2, 8);
            return cp >= 0 && appendUtf8(res, (unsigned long)cp) ? i + 9 : 0;
        }
        if (i + 2 < raw.size() && raw[i + 2] == '{') {
            size_t close = raw.find('}', i + 3);
            if (close == std::string::npos || close == i + 3 || close - (i + 3) > 6) return 0;
            long cp = hexAt(raw, i + 3, close - (i + 3));
            return cp >= 0 && appendUtf8(res, (unsigned long)cp) ? close : 0;
        }
        long cp = hexAt(raw, i + 2, 4);
        if (cp < 0) return 0;
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 7 < raw.size() && raw[i + 6] == '\\' && raw[i + 7] == 'u') {
            long lo = hexAt(raw, i + 8, 4);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                appendUtf8(res, 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00));
                return i + 11;
            }
        }
        return appendUtf8(res, (unsigned long)cp) ? i + 5 : 0;
    }

    std::string unescapeString(const std::string& raw) {
        std::string res;
        for (size_t i = 0; i < raw.size(); i++) {
            if (raw[i] == '\\' && i + 1 < raw.size() && (raw[i + 1] == 'u' || raw[i + 1] == 'U')) {
                if (size_t last = unicodeEscape(raw, i, res)) {
                    i = last;
                    continue;
                }
            }
            if (raw[i] == '\\' && i + 1 < raw.size()) {
                switch (raw[i + 1]) {
                    case 'n':  res += '\n'; break;
                    case 't':  res += '\t'; break;
                    case 'r':  res += '\r'; break;
                    case 'a':  res += '\a'; break;
                    case 'b':  res += '\b'; break;
                    case 'f':  res += '\f'; break;
                    case 'v':  res += '\v'; break;
                    case '\\': res += '\\'; break;
                    case '"':  res += '\"'; break;
                    case '\'': res += '\''; break;
                    // `\$` is a literal `$`: the lexer already keeps it from
                    // starting `${…}`, but the backslash was left in.
                    case '$':  res += '$'; break;
                    case 'x': {
                        // \xNN — 2 hex digits (e.g. \x1b for ESC)
                        auto isHex = [](char c) {
                            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
                        };
                        if (i + 3 < raw.size() && isHex(raw[i + 2]) && isHex(raw[i + 3])) {
                            char buf[3] = { raw[i + 2], raw[i + 3], '\0' };
                            res += (char)std::strtol(buf, nullptr, 16);
                            i += 2;  // consume the two hex digits in addition to the i++ below
                        } else {
                            res += raw[i]; res += raw[i + 1];
                        }
                        break;
                    }
                    default: res += raw[i]; res += raw[i + 1];
                }
                i++;
            } else {
                res += raw[i];
            }
        }
        return res;
    }

   private:
    int lambdaCounter = 0;

    Value* handleExpression(Node* node);

    // Box any Value* to i8* for storage in a lambda env or return from lambda
    Value* boxToVoidPtr(Value* val) {
        Type* i8PtrTy = Type::getInt8PtrTy(Context);
        if (!val || val->getType()->isVoidTy())
            return ConstantPointerNull::get(cast<PointerType>(i8PtrTy));
        if (val->getType() == i8PtrTy)
            return val;
        if (val->getType()->isPointerTy()) {
            // Plain bitcast — the value is already in pointer form,
            // so we just reinterpret as i8*. NOTE: we intentionally
            // do NOT auto-call `__str` on user structs here. An
            // older version did, on the theory that boxToVoidPtr
            // was always feeding `print()`, but it's also the
            // canonical "send a value through a Callable return /
            // generic i8* slot" path. Auto-stringifying a Response
            // before handing it back to the caller of
            // `srv.listen(..., handler)` corrupted the value: the
            // caller bitcast the String* back to Response* and
            // read garbage offsets. The print/format path has its
            // own valueToString helper in BuiltinGen, so removing
            // the auto-str here just routes stringification through
            // the consumer that asked for it.
            return Builder.CreateBitCast(val, i8PtrTy);
        }
        // i1 booleans: box as Any_Bool so quirk_opaque_to_string returns "true"/"false"
        if (val->getType()->isIntegerTy(1)) {
            Function* boxBool = TheModule->getFunction("Core_Primitives_Any_box_bool");
            if (!boxBool) {
                FunctionType* ft = FunctionType::get(
                    Type::getInt8PtrTy(Context),
                    {Type::getInt32Ty(Context)}, false);
                boxBool = Function::Create(ft, Function::ExternalLinkage,
                                           "Core_Primitives_Any_box_bool", TheModule.get());
            }
            Value* ext = Builder.CreateZExt(val, Type::getInt32Ty(Context));
            return Builder.CreateCall(boxBool, {ext});
        }
        if (val->getType()->isIntegerTy())
            return quirk::boxIntToOpaque(Context, TheModule.get(), Builder, val, i8PtrTy);
        if (val->getType()->isDoubleTy()) {
            // Route through `Any_box_double` so the value survives a
            // round-trip through `quirk_opaque_to_string`. The
            // previous `bitcast → inttoptr` trick stored the double's
            // raw bit pattern as a fake pointer; when a Double was
            // stored in a tuple, list, or map and the container was
            // printed later, the renderer tried to dereference that
            // pretend-pointer (3.14's bit pattern reads as a wild
            // memory address) and SIGSEGV'd. Boxing produces a real
            // heap Any* with ANY_DOUBLE tag that the runtime can
            // safely inspect.
            Function* boxDbl = TheModule->getFunction("Core_Primitives_Any_box_double");
            if (!boxDbl) {
                FunctionType* ft = FunctionType::get(
                    i8PtrTy, {Type::getDoubleTy(Context)}, false);
                boxDbl = Function::Create(ft, Function::ExternalLinkage,
                                          "Core_Primitives_Any_box_double",
                                          TheModule.get());
            }
            return Builder.CreateCall(boxDbl, {val});
        }
        return ConstantPointerNull::get(cast<PointerType>(i8PtrTy));
    }

    // Unbox an i8* argument to the expected type based on the lambda parameter annotation
    Value* unboxLambdaParam(Value* raw, const std::string& type) {
        // Two Any encodings can show up here:
        //   - Inline-tag (`IntToPtr(N)`) — fast path used for
        //     non-zero ints. Raw PtrToInt round-trips the value.
        //   - Heap Any* (from box_int / box_double) — used for
        //     zero ints (v3.2.0 BoxInt fix) and any value that
        //     went through `Any_box_*`. Raw PtrToInt would give
        //     the pointer address, not the contained value.
        // Route both through the runtime helpers so the lambda
        // sees the same Int it was conceptually passed.
        if (type == "Int" || type == "Int32") {
            Value* n = quirk::decodeUntypedInt(Context, TheModule.get(), Builder, raw);
            return type == "Int32" ? Builder.CreateTrunc(n, Type::getInt32Ty(Context)) : n;
        }
        if (type == "Bool") {
            // What the value holds: an untyped Bool is a boxed Bool, never
            // null, so `!= null` read a boxed false as true (a prop
            // `:done="false"`, a set_field, a `fn(on: Bool)` given false).
            Type* i8p = Type::getInt8PtrTy(Context);
            FunctionCallee asBool = TheModule->getOrInsertFunction(
                "quirk_any_as_bool", Type::getInt32Ty(Context), i8p);
            Value* r = raw->getType() == i8p ? raw : Builder.CreateBitCast(raw, i8p);
            return Builder.CreateICmpNE(Builder.CreateCall(asBool, {r}, "lambda_unbox_bool"),
                                        ConstantInt::get(Type::getInt32Ty(Context), 0), "lambdabool");
        }
        if (type == "Float" || type == "Double") {
            Type* i8p = Type::getInt8PtrTy(Context);
            FunctionCallee toDbl = TheModule->getOrInsertFunction(
                "quirk_opaque_to_double", Type::getDoubleTy(Context), i8p);
            return Builder.CreateCall(toDbl, {raw}, "lambda_unbox_dbl");
        }
        if (!type.empty() && StructTypes.count(type))
            return Builder.CreateBitCast(raw, PointerType::getUnqual(StructTypes[type]));
        return raw; // pass through as i8*
    }

    // The real arguments of a Callable-ABI thunk (`i8*(i8* env, i8*…)`),
    // unboxed to `funcNode`'s parameter types; a slot at or after the
    // QUIRK_NOARG sentinel takes its default. `skipSelf` leaves out a
    // method's `self` (the constructor thunk allocates it).
    std::vector<Value*> unboxThunkArgs(Function* thunk, FunctionNode* funcNode, bool skipSelf) {
        std::vector<Value*> raws;
        auto it = thunk->arg_begin();
        for (++it; it != thunk->arg_end(); ++it) raws.push_back(&*it);   // skip env
        return unboxArgsWithDefaults(raws, funcNode, skipSelf);
    }

    // `raws` (i8*, boxed) unboxed to `funcNode`'s parameter types. A slot
    // with a default is only real if neither it nor an earlier slot is
    // the QUIRK_NOARG sentinel (emitCallableCall appends one after the
    // last real argument); otherwise the default expression is used.
    std::vector<Value*> unboxArgsWithDefaults(const std::vector<Value*>& raws, FunctionNode* funcNode, bool skipSelf) {
        std::vector<Value*> realArgs;
        auto argIt = raws.begin();
        std::vector<const Parameter*> params;
        for (auto& p : funcNode->parameters)
            if (!skipSelf || p.name != "self") params.push_back(&p);
        Value* sentinel = nullptr;
        Value* ended = nullptr; // i1: the sentinel was seen at or before this slot
        for (size_t i = 0; i < params.size() && argIt != raws.end(); i++, ++argIt) {
            Value* raw = *argIt;
            auto& param = *params[i];
            raw->setName(param.name);
            if (!sentinel) sentinel = noArgSentinel();
            Value* isEnd = Builder.CreateICmpEQ(raw, sentinel, param.name + "_noarg");
            ended = ended ? Builder.CreateOr(ended, isEnd) : isEnd;
            if (!param.defaultValue) {
                realArgs.push_back(unboxLambdaParam(raw, param.type));
                continue;
            }
            Function* fn = Builder.GetInsertBlock()->getParent();
            BasicBlock* givenBB = BasicBlock::Create(Context, param.name + "_given", fn);
            BasicBlock* dfltBB  = BasicBlock::Create(Context, param.name + "_default", fn);
            BasicBlock* joinBB  = BasicBlock::Create(Context, param.name + "_join", fn);
            Builder.CreateCondBr(ended, dfltBB, givenBB);
            Builder.SetInsertPoint(givenBB);
            Value* given = unboxLambdaParam(raw, param.type);
            BasicBlock* givenEnd = Builder.GetInsertBlock();
            Builder.SetInsertPoint(dfltBB);
            Value* dflt = handleExpression(param.defaultValue.get());
            if (dflt && given && dflt->getType() != given->getType())
                dflt = quirk::coerceToType(dflt, given->getType(), Context, Builder, TheModule.get());
            if (!dflt || !given || dflt->getType() != given->getType())
                dflt = given ? Constant::getNullValue(given->getType()) : nullptr;
            BasicBlock* dfltEnd = Builder.GetInsertBlock();
            Builder.CreateBr(joinBB);
            Builder.SetInsertPoint(givenEnd);
            Builder.CreateBr(joinBB);
            Builder.SetInsertPoint(joinBB);
            PHINode* phi = Builder.CreatePHI(given->getType(), 2, param.name);
            phi->addIncoming(given, givenEnd);
            phi->addIncoming(dflt, dfltEnd);
            realArgs.push_back(phi);
        }

        return realArgs;
    }

    // Generate (or fetch from cache) a `i8*(i8* env, i8*…)` thunk that wraps
    // a user-defined function in the Callable ABI: unbox each i8* arg to its
    // declared type, call the real function, box the return back to i8*.
    //
    // The thunk lets `define`d functions be used as first-class Callable
    // values — passed as args, stored in variables, returned. The env pointer
    // is unused (always null) because user-defined functions have no captures.
    //
    // Returns the thunk Function*; the caller allocates the wrapping Callable
    // struct {thunk, null} at the use site.
    Function* getOrCreateFunctionThunk(const std::string& fnName) {
        if (functionThunkCache.count(fnName)) return functionThunkCache[fnName];
        if (!functionDeclarations.count(fnName)) return nullptr;
        FunctionNode* funcNode = functionDeclarations[fnName];
        Function* realFn = resolveFunction(fnName, currentCodegenClass);
        if (!realFn) return nullptr;
        Type* i8PtrTy = Type::getInt8PtrTy(Context);

        std::vector<Type*> thunkParamTypes = {i8PtrTy}; // env (unused)
        for (size_t i = 0; i < funcNode->parameters.size(); i++)
            thunkParamTypes.push_back(i8PtrTy);
        FunctionType* thunkTy = FunctionType::get(i8PtrTy, thunkParamTypes, false);
        Function* thunk = Function::Create(
            thunkTy, Function::InternalLinkage,
            fnName + "__cb_thunk", TheModule.get());

        // Stash current insert point — we'll restore after writing the thunk body.
        BasicBlock* savedBB = Builder.GetInsertBlock();
        BasicBlock* entryBB = BasicBlock::Create(Context, "entry", thunk);
        Builder.SetInsertPoint(entryBB);

        std::vector<Value*> realArgs = unboxThunkArgs(thunk, funcNode, false);

        // Call the real function and box the result back to i8*.
        Value* result = Builder.CreateCall(realFn, realArgs);
        if (funcNode->returnType == "void") {
            Builder.CreateRet(ConstantPointerNull::get(cast<PointerType>(i8PtrTy)));
        } else {
            Builder.CreateRet(boxToVoidPtr(result));
        }

        if (savedBB) Builder.SetInsertPoint(savedBB);
        functionThunkCache[fnName] = thunk;
        return thunk;
    }

    // A struct name used as a value (`router.add("/", CounterPage)`): a
    // Callable that constructs one — same arguments as its __init (or none).
    Function* getOrCreateConstructorThunk(const std::string& structName) {
        std::string key = "struct:" + structName;
        if (functionThunkCache.count(key)) return functionThunkCache[key];
        Type* i8PtrTy = Type::getInt8PtrTy(Context);
        Function* initFn = structGen->findInitFunction(structName);
        FunctionNode* initNode = nullptr;
        if (initFn && functionDeclarations.count(initFn->getName().str()))
            initNode = functionDeclarations[initFn->getName().str()];
        if (initFn && !initNode) return nullptr;   // an extern __init we can't describe
        size_t nParams = 0;
        if (initNode)
            for (auto& p : initNode->parameters) if (p.name != "self") nParams++;
        std::vector<Type*> thunkParamTypes(nParams + 1, i8PtrTy);
        FunctionType* thunkTy = FunctionType::get(i8PtrTy, thunkParamTypes, false);
        Function* thunk = Function::Create(thunkTy, Function::InternalLinkage,
                                           structName + "__ctor_thunk", TheModule.get());
        BasicBlock* savedBB = Builder.GetInsertBlock();
        Builder.SetInsertPoint(BasicBlock::Create(Context, "entry", thunk));
        std::vector<Value*> args;
        if (initNode) args = unboxThunkArgs(thunk, initNode, true);
        Value* obj = structGen->allocateAndInit(structName, args);
        Builder.CreateRet(obj ? Builder.CreateBitCast(obj, i8PtrTy)
                              : ConstantPointerNull::get(cast<PointerType>(i8PtrTy)));
        if (savedBB) Builder.SetInsertPoint(savedBB);
        functionThunkCache[key] = thunk;
        return thunk;
    }

    // Run-time reflection for struct `S` (what `live` templates use to read
    // `{{ count }}` and run `@click="reset"`):
    //   i8* S__reflect(i8* self, i32 op, i8* name, i8** args)
    // op 0: field value (boxed) · 1: set field to args[0] · 2: call method
    // with args (padded with QUIRK_NOARG: defaults apply) · 3: has field ·
    // 4: has method. A name it doesn't have returns QUIRK_NOARG. Fields and
    // methods are S's own or inherited (the nearest class's method wins:
    // S's override). `fieldsOut` / `methodsOut` get the names, comma-separated.
    Function* emitReflectFunction(const std::string& S, std::string& fieldsOut, std::string& methodsOut) {
        const std::vector<std::string>* layout = structGen->layoutOf(S);
        if (!layout || !StructTypes.count(S) || StructTypes[S]->isOpaque()) return nullptr;
        StructType* st = StructTypes[S];
        Type* i8p = Type::getInt8PtrTy(Context);
        Type* i32 = Type::getInt32Ty(Context);

        // Methods: walk S then its ancestors; the first class defining a name wins.
        std::vector<std::pair<std::string, FunctionNode*>> methods;
        std::set<std::string> seenM;
        std::function<void(const std::string&)> collect = [&](const std::string& cls) {
            std::vector<std::pair<std::string, FunctionNode*>> own;
            for (const auto& [fname, fn] : functionDeclarations) {
                if (fn->cls != cls || fn->isExtern) continue;
                if (fname.size() <= cls.size() + 1 || fname.compare(0, cls.size() + 1, cls + "_") != 0) continue;
                std::string raw = fname.substr(cls.size() + 1);
                if (raw.empty() || raw[0] == '_') continue;  // __init / __str / private `_name`
                if (fn->isStatic) continue;
                if (!fn->genericTemplate && seenM.insert(raw).second) own.push_back({raw, fn});
            }
            std::sort(own.begin(), own.end(), [](auto& a, auto& b) { return a.first < b.first; });
            for (auto& m : own) methods.push_back(m);
            auto h = structHierarchy.find(cls);
            if (h != structHierarchy.end()) for (const auto& p : h->second) collect(p);
        };
        collect(S);

        // Declared field type names (for unboxing on set), through the hierarchy.
        auto fieldType = [&](const std::string& f) -> std::string {
            std::function<std::string(const std::string&)> find = [&](const std::string& cls) -> std::string {
                auto it = structFieldTypes.find(cls);
                if (it != structFieldTypes.end() && it->second.count(f)) return it->second.at(f);
                auto h = structHierarchy.find(cls);
                if (h != structHierarchy.end())
                    for (const auto& p : h->second) { std::string t = find(p); if (!t.empty()) return t; }
                return "";
            };
            return find(S);
        };

        FunctionType* ft = FunctionType::get(i8p, {i8p, i32, i8p, PointerType::getUnqual(i8p)}, false);
        Function* fnR = Function::Create(ft, Function::InternalLinkage, S + "__reflect", TheModule.get());
        IRBuilderBase::InsertPointGuard guard(Builder);
        BasicBlock* entry = BasicBlock::Create(Context, "entry", fnR);
        Builder.SetInsertPoint(entry);
        Value* selfRaw = fnR->getArg(0);
        Value* op = fnR->getArg(1);
        Value* name = fnR->getArg(2);
        Value* args = fnR->getArg(3);
        Value* selfPtr = Builder.CreateBitCast(selfRaw, PointerType::getUnqual(st));
        Value* missing = Builder.CreateBitCast(noArgSentinel(), i8p);
        FunctionCallee strcmpFn = TheModule->getOrInsertFunction("strcmp", FunctionType::get(i32, {i8p, i8p}, false));

        BasicBlock* miss = BasicBlock::Create(Context, "missing", fnR);
        BasicBlock* bGet = BasicBlock::Create(Context, "get", fnR);
        BasicBlock* bSet = BasicBlock::Create(Context, "set", fnR);
        BasicBlock* bCall = BasicBlock::Create(Context, "call", fnR);
        BasicBlock* bHasF = BasicBlock::Create(Context, "hasf", fnR);
        BasicBlock* bHasM = BasicBlock::Create(Context, "hasm", fnR);
        SwitchInst* sw = Builder.CreateSwitch(op, miss, 5);
        sw->addCase(ConstantInt::get(cast<IntegerType>(i32), 0), bGet);
        sw->addCase(ConstantInt::get(cast<IntegerType>(i32), 1), bSet);
        sw->addCase(ConstantInt::get(cast<IntegerType>(i32), 2), bCall);
        sw->addCase(ConstantInt::get(cast<IntegerType>(i32), 3), bHasF);
        sw->addCase(ConstantInt::get(cast<IntegerType>(i32), 4), bHasM);
        Builder.SetInsertPoint(miss);
        Builder.CreateRet(missing);

        // One block chain per op: `if name == "x" { ... }` for each candidate.
        auto chain = [&](BasicBlock* start, const std::vector<std::string>& names,
                         std::function<void(size_t)> body) {
            Builder.SetInsertPoint(start);
            for (size_t i = 0; i < names.size(); i++) {
                BasicBlock* hit = BasicBlock::Create(Context, "is_" + names[i], fnR);
                BasicBlock* next = BasicBlock::Create(Context, "not_" + names[i], fnR);
                Value* c = Builder.CreateCall(strcmpFn, {name, Builder.CreateGlobalStringPtr(names[i])});
                Builder.CreateCondBr(Builder.CreateICmpEQ(c, ConstantInt::get(i32, 0)), hit, next);
                Builder.SetInsertPoint(hit);
                body(i);
                Builder.SetInsertPoint(next);
            }
            Builder.CreateRet(missing);
        };

        std::vector<std::string> fields;
        std::vector<unsigned> fieldIdx;
        for (unsigned i = 0; i < layout->size(); i++) {
            const std::string& f = (*layout)[i];
            if (f == "__type_id" || f.empty() || i >= st->getNumElements()) continue;
            fields.push_back(f);
            fieldIdx.push_back(i);
        }
        std::vector<std::string> mnames;
        for (auto& m : methods) mnames.push_back(m.first);

        // An enum field reads as its variant's name and is set from a name
        // (or an ordinal): templates show `{{ status }}` and compare
        // `status == "Error"`, props pass `status="Error"`.
        auto enumOf = [&](const std::string& f) -> std::string {
            std::string t = fieldType(f);
            return enumVariants.count(t) ? t : "";
        };
        chain(bGet, fields, [&](size_t i) {
            Value* ptr = Builder.CreateStructGEP(st, selfPtr, fieldIdx[i]);
            Value* v = Builder.CreateLoad(st->getElementType(fieldIdx[i]), ptr);
            std::string en = enumOf(fields[i]);
            if (!en.empty() && v->getType()->isIntegerTy()) {
                if (Function* strFn = TheModule->getFunction("__" + en + "_str")) {
                    Value* ord = Builder.CreateSExtOrTrunc(v, Type::getInt32Ty(Context));
                    Builder.CreateRet(Builder.CreateBitCast(Builder.CreateCall(strFn, {ord}), i8p));
                    return;
                }
            }
            Builder.CreateRet(boxToVoidPtr(v));
        });
        chain(bSet, fields, [&](size_t i) {
            Type* fty = st->getElementType(fieldIdx[i]);
            Value* raw = Builder.CreateLoad(i8p, args);
            std::string en = enumOf(fields[i]);
            if (!en.empty() && fty->isIntegerTy()) {
                std::string names;
                for (size_t k = 0; k < enumVariants[en].size(); k++) names += (k ? "," : "") + enumVariants[en][k];
                FunctionCallee ordFn = TheModule->getOrInsertFunction("quirk_reflect_enum_ordinal",
                    FunctionType::get(i32, {i8p, i8p}, false));
                Value* ord = Builder.CreateCall(ordFn, {raw, Builder.CreateGlobalStringPtr(names)});
                BasicBlock* okBB = BasicBlock::Create(Context, "enum_ok", fnR);
                BasicBlock* badBB = BasicBlock::Create(Context, "enum_bad", fnR);
                Builder.CreateCondBr(Builder.CreateICmpSGE(ord, ConstantInt::get(i32, 0)), okBB, badBB);
                Builder.SetInsertPoint(badBB);
                Builder.CreateRet(missing);
                Builder.SetInsertPoint(okBB);
                Builder.CreateStore(Builder.CreateSExtOrTrunc(ord, fty), Builder.CreateStructGEP(st, selfPtr, fieldIdx[i]));
                Builder.CreateRet(selfRaw);
                return;
            }
            std::string tname = fieldType(fields[i]);
            Value* v = unboxLambdaParam(raw, tname);
            if (v->getType() != fty) v = quirk::coerceToType(v, fty, Context, Builder, TheModule.get());
            if (v->getType() != fty) {
                if (v->getType()->isPointerTy() && fty->isPointerTy()) v = Builder.CreateBitCast(v, fty);
                else { Builder.CreateRet(missing); return; }
            }
            Builder.CreateStore(v, Builder.CreateStructGEP(st, selfPtr, fieldIdx[i]));
            Builder.CreateRet(selfRaw);
        });
        chain(bHasF, fields, [&](size_t) { Builder.CreateRet(selfRaw); });
        chain(bHasM, mnames, [&](size_t) { Builder.CreateRet(selfRaw); });
        chain(bCall, mnames, [&](size_t i) {
            FunctionNode* fn = methods[i].second;
            Function* real = resolveFunction(fn->linkageName.empty() ? fn->name : fn->linkageName);
            if (!real) real = TheModule->getFunction(fn->name);
            if (!real) { Builder.CreateRet(missing); return; }
            std::vector<Value*> raws;
            size_t n = 0;
            for (auto& p : fn->parameters) if (p.name != "self") n++;
            for (size_t k = 0; k < n; k++)
                raws.push_back(Builder.CreateLoad(i8p, Builder.CreateGEP(i8p, args, ConstantInt::get(i32, k))));
            std::vector<Value*> vals = unboxArgsWithDefaults(raws, fn, true);
            std::vector<Value*> callArgs;
            Type* selfTy = real->getFunctionType()->getParamType(0);
            callArgs.push_back(Builder.CreateBitCast(selfRaw, selfTy));
            for (size_t k = 0; k < vals.size() && k + 1 < real->arg_size(); k++) {
                Value* v = vals[k];
                Type* want = real->getFunctionType()->getParamType(k + 1);
                if (v && v->getType() != want) v = quirk::coerceToType(v, want, Context, Builder, TheModule.get());
                if (!v || v->getType() != want) {
                    if (v && v->getType()->isPointerTy() && want->isPointerTy()) v = Builder.CreateBitCast(v, want);
                    else v = Constant::getNullValue(want);
                }
                callArgs.push_back(v);
            }
            while (callArgs.size() < real->arg_size())
                callArgs.push_back(Constant::getNullValue(real->getFunctionType()->getParamType(callArgs.size())));
            Value* r = Builder.CreateCall(real, callArgs);
            Builder.CreateRet(r->getType()->isVoidTy() ? ConstantPointerNull::get(cast<PointerType>(i8p))
                                                       : boxToVoidPtr(r));
        });

        // "name:Type" (the declared type; "" when unknown).
        for (size_t i = 0; i < fields.size(); i++)
            fieldsOut += (i ? "," : "") + fields[i] + ":" + fieldType(fields[i]);
        for (size_t i = 0; i < mnames.size(); i++) methodsOut += (i ? "," : "") + mnames[i];
        return fnR;
    }

    // Address of the runtime's QUIRK_NOARG marker (see types.h).
    Value* noArgSentinel() {
        Type* i8Ty = Type::getInt8Ty(Context);
        GlobalVariable* gv = TheModule->getNamedGlobal("quirk_noarg_sentinel");
        if (!gv)
            gv = new GlobalVariable(*TheModule, i8Ty, false,
                                    GlobalValue::ExternalLinkage, nullptr,
                                    "quirk_noarg_sentinel");
        return gv;
    }

    // Allocate a Callable struct {thunk, null} pointing at the function `fnName`.
    // The struct is freshly allocated at every use site (cheap — 16 bytes).
    // Returns nullptr if `fnName` isn't a known user-defined function.
    Value* emitFunctionAsCallable(const std::string& fnName) {
        return emitThunkAsCallable(getOrCreateFunctionThunk(fnName));
    }

    Value* emitThunkAsCallable(Function* thunk) {
        if (!thunk) return nullptr;
        Type* i8PtrTy = Type::getInt8PtrTy(Context);
        StructType* callableTy = StructTypes["Callable"];

        uint64_t callSz = TheModule->getDataLayout().getTypeAllocSize(callableTy);
        Value* raw = structGen->emitQuirkAlloc(structGen->objectTypeId("Callable"),
            ConstantInt::get(Type::getInt64Ty(Context), callSz));
        Value* callablePtr = Builder.CreateBitCast(raw, PointerType::getUnqual(callableTy));

        Value* fnField  = Builder.CreateStructGEP(callableTy, callablePtr, 0);
        Value* envField = Builder.CreateStructGEP(callableTy, callablePtr, 1);
        Builder.CreateStore(Builder.CreateBitCast(thunk, i8PtrTy), fnField);
        Builder.CreateStore(ConstantPointerNull::get(cast<PointerType>(i8PtrTy)), envField);
        return callablePtr;
    }

    // Collect free variable names referenced in the lambda body
    // Move local `varName` into a GC heap cell, so this scope and every
    // closure capturing it share one mutable slot (what `nonlocal x` does).
    void promoteToNonlocalCell(const std::string& varName) {
        // Only a local moves into a cell. A top-level variable is a global
        // every function and lambda already reads and writes in place: a
        // cell made for one in a lambda (`nonlocal count` in a lambda at
        // the top level) was the lambda's own copy, and the global never
        // changed.
        if (!varGen->hasLocal(varName) || varGen->isNonlocal(varName)) return;
        Value* curVal = varGen->resolveVariable(varName);
        if (!curVal) return;
        FunctionCallee gcMallocFn = TheModule->getOrInsertFunction(
            "GC_malloc", Type::getInt8PtrTy(Context), Type::getInt64Ty(Context));
        // Box for the cell — routes Int/Double/Bool through
        // Any* heap-box so 0/false aren't stored as NULL.
        Value* boxed = varGen->boxForNonlocalCell(curVal);
        Value* cell = Builder.CreateCall(gcMallocFn,
            {ConstantInt::get(Type::getInt64Ty(Context), 8)}, varName + "_cell");
        Value* cellI8pp = Builder.CreateBitCast(cell,
            PointerType::getUnqual(Type::getInt8PtrTy(Context)));
        Builder.CreateStore(boxed, cellI8pp);
        // Replaces the existing variable binding.
        varGen->defineNonlocalCell(varName, cell);
    }

    // Names a lambda body declares `nonlocal` (in nested blocks and inner
    // lambdas too).
    void collectDeclaredNonlocals(const std::vector<std::unique_ptr<Node>>& stmts, std::set<std::string>& out) {
        for (const auto& st : stmts) {
            Node* n = st.get();
            if (auto nl = dynamic_cast<NonlocalNode*>(n)) {
                if (!nl->isGlobal) out.insert(nl->vars.begin(), nl->vars.end());
            } else if (auto i = dynamic_cast<IfNode*>(n)) {
                collectDeclaredNonlocals(i->thenBranch, out);
                for (auto& eb : i->elIfBranches) collectDeclaredNonlocals(eb.body, out);
                collectDeclaredNonlocals(i->elseBranch, out);
            } else if (auto w = dynamic_cast<WhileNode*>(n)) {
                collectDeclaredNonlocals(w->body, out);
            } else if (auto f = dynamic_cast<ForNode*>(n)) {
                collectDeclaredNonlocals(f->body, out);
            } else if (auto t = dynamic_cast<TryCatchNode*>(n)) {
                collectDeclaredNonlocals(t->tryBlock, out);
                for (auto& cb : t->catchBlocks) collectDeclaredNonlocals(cb.body, out);
                collectDeclaredNonlocals(t->finallyBlock, out);
            } else if (auto m = dynamic_cast<MatchNode*>(n)) {
                for (auto& arm : m->arms) collectDeclaredNonlocals(arm.body, out);
            }
        }
    }

    // Names a lambda body assigns (`x = ...`, `x += ...`) and names it
    // declares itself (`x := ...`), through nested blocks — not into
    // nested lambdas, which get their own analysis.
    void collectAssignedNames(const std::vector<std::unique_ptr<Node>>& stmts,
                              std::set<std::string>& assigned, std::set<std::string>& declared) {
        for (const auto& st : stmts) {
            Node* n = st.get();
            if (auto vd = dynamic_cast<VarDeclNode*>(n)) {
                if (auto lit = dynamic_cast<LiteralNode*>(vd->lhs.get())) {
                    if (vd->op == ":=" || !vd->typeAnnotation.empty()) declared.insert(lit->value);
                    else assigned.insert(lit->value);
                }
            } else if (auto i = dynamic_cast<IfNode*>(n)) {
                collectAssignedNames(i->thenBranch, assigned, declared);
                for (auto& eb : i->elIfBranches) collectAssignedNames(eb.body, assigned, declared);
                collectAssignedNames(i->elseBranch, assigned, declared);
            } else if (auto w = dynamic_cast<WhileNode*>(n)) {
                collectAssignedNames(w->body, assigned, declared);
            } else if (auto f = dynamic_cast<ForNode*>(n)) {
                collectAssignedNames(f->body, assigned, declared);
            } else if (auto t = dynamic_cast<TryCatchNode*>(n)) {
                collectAssignedNames(t->tryBlock, assigned, declared);
                for (auto& cb : t->catchBlocks) collectAssignedNames(cb.body, assigned, declared);
                collectAssignedNames(t->finallyBlock, assigned, declared);
            } else if (auto m = dynamic_cast<MatchNode*>(n)) {
                for (auto& arm : m->arms) collectAssignedNames(arm.body, assigned, declared);
            }
        }
    }

    void collectFreeVars(LambdaNode* node, std::vector<std::string>& freeVars) {
        std::set<std::string> paramSet;
        for (const auto& p : node->params) paramSet.insert(p.name);
        std::set<std::string> seen;

        std::function<void(Node*)> walk = [&](Node* n) {
            if (!n) return;
            if (auto lit = dynamic_cast<LiteralNode*>(n)) {
                const std::string& name = lit->value;
                if (name.empty() || std::isdigit((unsigned char)name[0])) return;
                if (name[0] == '"' || name[0] == '\'') return;
                if (name == "true" || name == "false" || name == "null" || name == "super") return;
                if (paramSet.count(name) || seen.count(name)) return;
                // Module-level globals are NOT captured — the lambda reads
                // and writes them directly through their GlobalVariable so
                // every invocation sees the current value. Capturing them
                // here would snapshot the value at lambda-creation time.
                // A local of the same name (a parameter `app` in a library
                // while the program has a global `app`) shadows it, and is
                // captured: the lambda used to read the global instead.
                if (varGen->isGlobal(name) && !varGen->hasLocal(name)) return;
                if (varGen->exists(name)) { seen.insert(name); freeVars.push_back(name); }
                return;
            }
            if (auto b = dynamic_cast<BinaryOpNode*>(n)) { walk(b->left.get()); walk(b->right.get()); }
            else if (auto c = dynamic_cast<CallNode*>(n)) {
                walk(c->callee.get());
                for (auto& a : c->args) walk(a.value.get());
            }
            else if (auto m = dynamic_cast<MemberAccessNode*>(n)) { walk(m->object.get()); }
            else if (auto v = dynamic_cast<VarDeclNode*>(n)) {
                // Always walk the RHS expression. For reassignment
                // (`x = expr`, op="="), also walk the LHS so a
                // write-only nonlocal reference is captured —
                // `fn() => { nonlocal x; x = 7 }` used to silently
                // create a fresh local because `x` only appeared as
                // an assignment target and the walker never saw it.
                // For `:=` declarations the LHS is a brand-new local
                // binding and doesn't need capture.
                walk(v->expression.get());
                // Compound assignments (`x += 1`) read the target too — it
                // wasn't captured, and the lambda's `+=` compiled to nothing.
                if (v->op != ":=" && v->typeAnnotation.empty()) walk(v->lhs.get());
            }
            else if (auto r = dynamic_cast<ReturnNode*>(n)) { walk(r->expression.get()); }
            else if (auto i = dynamic_cast<IfNode*>(n)) {
                walk(i->condition.get());
                for (auto& s : i->thenBranch) walk(s.get());
                for (auto& eb : i->elIfBranches) {
                    walk(eb.condition.get());
                    for (auto& s : eb.body) walk(s.get());
                }
                for (auto& s : i->elseBranch) walk(s.get());
            }
            // Loops inside a lambda body need their inner references picked
            // up too — without this, `fn() => { while cond { it() } }` lost
            // the capture of outer-scope `it` and `cond`.
            else if (auto w = dynamic_cast<WhileNode*>(n)) {
                walk(w->condition.get());
                for (auto& s : w->body) walk(s.get());
            }
            else if (auto f = dynamic_cast<ForNode*>(n)) {
                walk(f->iterable.get());
                for (auto& s : f->body) walk(s.get());
            }
            else if (auto m = dynamic_cast<MatchNode*>(n)) {
                walk(m->scrutinee.get());
                for (auto& arm : m->arms) {
                    for (auto& p : arm.patterns) walk(p.get());
                    if (arm.guard) walk(arm.guard.get());
                    for (auto& s : arm.body) walk(s.get());
                }
            }
            else if (auto t = dynamic_cast<TryCatchNode*>(n)) {
                for (auto& s : t->tryBlock) walk(s.get());
                for (auto& cb : t->catchBlocks) for (auto& s : cb.body) walk(s.get());
                for (auto& s : t->finallyBlock) walk(s.get());
            }
            else if (auto th = dynamic_cast<ThrowNode*>(n)) {
                if (th->expression) walk(th->expression.get());
                if (th->cause) walk(th->cause.get());
            }
            else if (auto tup = dynamic_cast<TupleLiteralNode*>(n)) {
                for (auto& e : tup->elements) walk(e.get());
            }
            else if (auto lst = dynamic_cast<ListLiteralNode*>(n)) {
                for (auto& e : lst->elements) walk(e.get());
            }
            // Names used only inside these weren't captured: the lambda read
            // an unbound variable (a compiler crash, e.g. a captured list in
            // `res.render("p.html", {"notes": notes})`).
            else if (auto mp = dynamic_cast<MapLiteralNode*>(n)) {
                for (auto& kv : mp->elements) { walk(kv.first.get()); walk(kv.second.get()); }
            }
            else if (auto st = dynamic_cast<SetLiteralNode*>(n)) {
                for (auto& e : st->elements) walk(e.get());
            }
            else if (auto lc = dynamic_cast<ListComprehensionNode*>(n)) {
                walk(lc->expr.get()); walk(lc->iterable.get());
                if (lc->condition) walk(lc->condition.get());
            }
            else if (auto mc = dynamic_cast<MapComprehensionNode*>(n)) {
                walk(mc->keyExpr.get()); walk(mc->valExpr.get()); walk(mc->iterable.get());
                if (mc->condition) walk(mc->condition.get());
            }
            else if (auto rg = dynamic_cast<RangeLiteralNode*>(n)) {
                if (rg->start) walk(rg->start.get());
                if (rg->end) walk(rg->end.get());
            }
            else if (auto tn = dynamic_cast<TernaryNode*>(n)) {
                walk(tn->condition.get()); walk(tn->thenExpr.get()); walk(tn->elseExpr.get());
            }
            else if (auto sl = dynamic_cast<SliceNode*>(n)) {
                walk(sl->object.get());
                if (sl->start) walk(sl->start.get());
                if (sl->end) walk(sl->end.get());
            }
            else if (auto ctor = dynamic_cast<ConstructorNode*>(n)) {
                for (auto& a : ctor->args) walk(a.value.get());
            }
            else if (auto wn = dynamic_cast<WithNode*>(n)) {
                walk(wn->resource.get());
                for (auto& s2 : wn->body) walk(s2.get());
            }
            else if (auto dn = dynamic_cast<DeleteNode*>(n)) {
                walk(dn->target.get());
            }
            else if (auto lm = dynamic_cast<LambdaNode*>(n)) {
                // Nested lambda: only capture outer refs (don't recurse into inner params)
                if (lm->isExpression) walk(lm->exprBody.get());
                else for (auto& s : lm->stmtBody) walk(s.get());
            }
        };

        if (node->isExpression) walk(node->exprBody.get());
        else for (auto& s : node->stmtBody) walk(s.get());
    }

    Value* handleLambda(LambdaNode* node) {
        auto flow = flowGen->enterFunction();
        Value* v = handleLambdaBody(node);
        flowGen->leaveFunction(flow);
        return v;
    }

    Value* handleLambdaBody(LambdaNode* node) {
        int idx = lambdaCounter++;
        Type* i8PtrTy = Type::getInt8PtrTy(Context);

        // 1. Collect captures
        std::vector<std::string> captureNames;
        collectFreeVars(node, captureNames);

        // `nonlocal x` inside the lambda shares the enclosing `x` — as in
        // Python, without the enclosing scope also writing `nonlocal x`.
        // It used to need both: with only the inner one, the lambda
        // mutated its own copy and a counter closure returned 1 forever.
        if (!node->isExpression) {
            std::set<std::string> declared;
            collectDeclaredNonlocals(node->stmtBody, declared);
            // A captured variable the lambda assigns (`count = count + 1`,
            // `done = true`) is shared with the enclosing function too, as
            // in JavaScript / Swift closures. Without `nonlocal` the lambda
            // used to change its own copy, silently — a click handler's
            // `clicks = clicks + 1` never reached the caller.
            std::set<std::string> assigned, ownDecls;
            collectAssignedNames(node->stmtBody, assigned, ownDecls);
            for (const auto& name : captureNames) {
                bool shared = declared.count(name) || (assigned.count(name) && !ownDecls.count(name));
                if (shared && varGen->hasLocal(name)) promoteToNonlocalCell(name);
            }
        }

        // Resolve current values of captured variables
        // For nonlocal (cell-boxed) vars, capture the raw cell i8* so the lambda shares mutation.
        std::vector<Value*> captureValues;
        std::vector<Type*>  captureTypes;
        std::vector<bool>   captureIsCell;
        Type* i8PtrTy_ = Type::getInt8PtrTy(Context);
        for (const auto& name : captureNames) {
            if (varGen->isNonlocal(name)) {
                Value* cellPtr = varGen->getCellPtr(name);
                if (cellPtr) {
                    captureValues.push_back(cellPtr);
                    captureTypes.push_back(i8PtrTy_);
                    captureIsCell.push_back(true);
                }
            } else {
                Value* val = varGen->resolveVariable(name);
                if (val) {
                    captureValues.push_back(val);
                    captureTypes.push_back(val->getType());
                    captureIsCell.push_back(false);
                }
            }
        }

        // 2. Create env struct type (may be empty if no captures)
        StructType* envType = StructType::create(
            Context, captureTypes, "__lambda_env_" + std::to_string(idx));

        // 3. Build lambda function: i8*(i8* env, i8* arg0, ...)
        std::vector<Type*> fnParamTypes = {i8PtrTy}; // env
        for (size_t i = 0; i < node->params.size(); i++)
            fnParamTypes.push_back(i8PtrTy);

        FunctionType* lambdaFnTy = FunctionType::get(i8PtrTy, fnParamTypes, false);
        Function* lambdaFn = Function::Create(
            lambdaFnTy, Function::InternalLinkage,
            "__lambda_" + std::to_string(idx), TheModule.get());

        BasicBlock* entryBB = BasicBlock::Create(Context, "entry", lambdaFn);

        // Save outer state
        auto savedVars       = varGen->snapshot();
        auto savedNonlocal   = varGen->snapshotNonlocal();
        BasicBlock* savedBB  = Builder.GetInsertBlock();
        std::string savedClass = currentCodegenClass;

        // Switch into the lambda function
        Builder.SetInsertPoint(entryBB);
        varGen->clear();
        // varEnumTypes tracks `s := SomeEnum(...)` bindings so `s.value`
        // codegens via the enum-accessor path. Clearing alongside
        // varGen avoids leaks across function boundaries — e.g. a
        // top-level `s := Status(404)` from one user file used to
        // make `s.value` in a library helper (Option.unwrap_or's
        // `case Some as s => return s.value`) route into
        // quirk_enum_value_int with a Some* receiver and crash IR.
        varEnumTypes.clear();

        // 4. Load captures from env
        auto argIt = lambdaFn->arg_begin();
        Value* envArg = &*argIt++;
        envArg->setName("env");

        if (!captureNames.empty()) {
            Value* envPtr = Builder.CreateBitCast(
                envArg, PointerType::getUnqual(envType), "env_ptr");
            for (size_t i = 0; i < captureNames.size(); i++) {
                Value* fieldPtr = Builder.CreateStructGEP(
                    envType, envPtr, (unsigned)i, captureNames[i] + "_ptr");
                Value* loaded = Builder.CreateLoad(captureTypes[i], fieldPtr, captureNames[i]);
                if (i < captureIsCell.size() && captureIsCell[i]) {
                    // Restore nonlocal cell — lambda shares the heap cell with the outer scope
                    varGen->defineNonlocalCell(captureNames[i], loaded);
                } else {
                    varGen->defineArgument(captureNames[i], loaded);
                }
            }
        }

        // 5. Bind lambda params (unboxed from i8*)
        for (size_t i = 0; i < node->params.size(); i++) {
            Value* rawArg = &*argIt++;
            rawArg->setName(node->params[i].name);
            Value* typed = unboxLambdaParam(rawArg, node->params[i].type);
            varGen->defineArgument(node->params[i].name, typed);
        }

        // 6. Generate body and return
        if (node->isExpression) {
            Value* result = handleExpression(node->exprBody.get());
            Value* boxed  = boxToVoidPtr(result);
            if (!Builder.GetInsertBlock()->getTerminator())
                Builder.CreateRet(boxed);
        } else {
            for (auto& stmt : node->stmtBody)
                handleStatement(stmt.get(), lambdaFn);
            if (!Builder.GetInsertBlock()->getTerminator())
                Builder.CreateRet(ConstantPointerNull::get(cast<PointerType>(i8PtrTy)));
        }

        // Restore outer state (including nonlocal cell metadata)
        Builder.SetInsertPoint(savedBB);
        varGen->restoreWithNonlocal(savedVars, savedNonlocal);
        currentCodegenClass = savedClass;

        // 7. Allocate env struct and store captured values
        FunctionCallee gcMallocFn = TheModule->getOrInsertFunction(
            "GC_malloc", i8PtrTy, Type::getInt64Ty(Context));

        Value* envAlloc;
        if (captureNames.empty()) {
            envAlloc = ConstantPointerNull::get(cast<PointerType>(i8PtrTy));
        } else {
            uint64_t envSz = TheModule->getDataLayout().getTypeAllocSize(envType);
            Value* envRaw = Builder.CreateCall(
                gcMallocFn, {ConstantInt::get(Type::getInt64Ty(Context), envSz)}, "env_alloc");
            Value* envCast = Builder.CreateBitCast(envRaw, PointerType::getUnqual(envType));
            for (size_t i = 0; i < captureNames.size(); i++) {
                Value* fieldPtr = Builder.CreateStructGEP(envType, envCast, (unsigned)i);
                Builder.CreateStore(captureValues[i], fieldPtr);
            }
            envAlloc = envRaw;
        }

        // 8. Allocate and populate Callable struct
        StructType* callableTy = StructTypes["Callable"];
        uint64_t callSz = TheModule->getDataLayout().getTypeAllocSize(callableTy);
        // quirk_alloc: the runtime type header lets an untyped value be
        // recognised as a Callable (`h()` on a List element).
        Value* callableRaw = structGen->emitQuirkAlloc(structGen->objectTypeId("Callable"),
            ConstantInt::get(Type::getInt64Ty(Context), callSz));
        Value* callablePtr = Builder.CreateBitCast(
            callableRaw, PointerType::getUnqual(callableTy));

        Value* fnField  = Builder.CreateStructGEP(callableTy, callablePtr, 0);
        Value* envField = Builder.CreateStructGEP(callableTy, callablePtr, 1);
        Builder.CreateStore(Builder.CreateBitCast(lambdaFn, i8PtrTy), fnField);
        Builder.CreateStore(envAlloc, envField);

        return callablePtr;
    }

    // Emit an indirect call through a Callable* with boxed arguments
    Value* emitCallableCall(Value* callablePtr, const std::vector<Value*>& argVals) {
        Type* i8PtrTy = Type::getInt8PtrTy(Context);
        StructType* callableTy = StructTypes["Callable"];

        Value* fnField  = Builder.CreateStructGEP(callableTy, callablePtr, 0);
        Value* envField = Builder.CreateStructGEP(callableTy, callablePtr, 1);
        Value* fnPtr    = Builder.CreateLoad(i8PtrTy, fnField, "fn_ptr");
        Value* envPtr   = Builder.CreateLoad(i8PtrTy, envField, "env_ptr");

        // Build call type: i8*(i8* env, i8* arg, ..., i8* QUIRK_NOARG).
        // The trailing sentinel tells a defaults-aware thunk where the real
        // arguments stop; callees with no defaults simply ignore it.
        std::vector<Type*> callTypes = {i8PtrTy};
        for (size_t i = 0; i <= argVals.size(); i++) callTypes.push_back(i8PtrTy);
        FunctionType* callTy = FunctionType::get(i8PtrTy, callTypes, false);

        Value* fnCast = Builder.CreateBitCast(fnPtr, PointerType::getUnqual(callTy));

        std::vector<Value*> callArgs = {envPtr};
        for (Value* v : argVals) callArgs.push_back(boxToVoidPtr(v));
        callArgs.push_back(noArgSentinel());

        return Builder.CreateCall(callTy, fnCast, callArgs, "lambda_result");
    }

    void handleUse(UseNode* node) {
        if (!node->alias.empty()) {
            // Explicit alias: from .path as alias
            activeModuleAliases[node->alias] = node->moduleName;
        } else if (node->filterList.empty()) {
            // Derive alias from last path component
            std::string alias = node->moduleName;
            size_t lastDot = alias.rfind('.');
            if (lastDot == std::string::npos) lastDot = alias.rfind('/');
            if (lastDot != std::string::npos) alias = alias.substr(lastDot + 1);
            activeModuleAliases[alias] = node->moduleName;
        }
    }

    // `iface` or an interface it (transitively) extends declares `method`;
    // returns its declared return type, or "" if none does.
    std::string interfaceMethodReturn(const std::string& iface, const std::string& method) {
        auto it = interfaceMethods.find(iface);
        if (it != interfaceMethods.end()) {
            auto m = it->second.find(method);
            if (m != it->second.end()) return m->second.empty() ? "void" : m->second;
        }
        auto ex = interfaceExtends.find(iface);
        if (ex != interfaceExtends.end())
            for (const auto& parent : ex->second) {
                std::string r = interfaceMethodReturn(parent, method);
                if (!r.empty()) return r;
            }
        return "";
    }

    // `cls` (or an ancestor, or an interface it implements) is `target`.
    bool derivesFrom(const std::string& cls, const std::string& target, std::set<std::string>& seen) {
        if (cls == target) return true;
        if (!seen.insert(cls).second) return false;
        for (const auto* parents : {declaredParents.count(cls) ? &declaredParents[cls] : nullptr,
                                    structHierarchy.count(cls) ? &structHierarchy[cls] : nullptr,
                                    interfaceExtends.count(cls) ? &interfaceExtends[cls] : nullptr})
            if (parents)
                for (const auto& p : *parents)
                    if (derivesFrom(p, target, seen)) return true;
        return false;
    }

    // `obj.method(args)` where `obj` is declared with an interface type.
    // The value is an untyped pointer (an interface has no layout); the
    // method-call path used to treat it as a String ("Unknown method
    // 'String.area'"). Switch on the object's runtime type id (its header)
    // over every struct implementing the interface and call that struct's
    // method — its own or an inherited one. Another type throws TypeError.
    // Returns nullptr to fall back when the interface doesn't declare it.
    Value* emitInterfaceDispatch(const std::string& iface, const std::string& method,
                                 Value* obj, CallNode* call) {
        std::string retName = interfaceMethodReturn(iface, method);
        if (retName.empty()) return nullptr;
        Type* retTy = typeGen->getLLVMType(retName);
        const bool isVoid = retTy->isVoidTy();

        // (struct, method function) for each implementation.
        std::vector<std::pair<std::string, Function*>> impls;
        for (const auto& [name, st] : StructTypes) {
            std::set<std::string> seen;
            if (!structGen->isVtableEligible(name) || !derivesFrom(name, iface, seen)) continue;
            std::function<Function*(const std::string&)> find = [&](const std::string& c) -> Function* {
                std::string fn = (method.rfind("__", 0) == 0) ? c + method : c + "_" + method;
                if (Function* f = TheModule->getFunction(fn)) return f;
                if (Function* f = resolveFunction(fn)) return f;
                if (structHierarchy.count(c))
                    for (const auto& p : structHierarchy[c])
                        if (Function* f = find(p)) return f;
                return nullptr;
            };
            if (Function* f = find(name)) impls.push_back({name, f});
        }
        if (impls.empty()) return nullptr;

        std::vector<Value*> rawArgs;
        for (const auto& a : call->args) rawArgs.push_back(handleExpression(a.value.get()));
        auto coerce = [&](Value* v, Type* want) -> Value* {
            if (!v || v->getType() == want) return v;
            return quirk::coerceToType(v, want, Context, Builder, TheModule.get());
        };

        // The type id sits in the 8-byte header just before the object.
        Type* i8 = Type::getInt8Ty(Context);
        Type* i32 = Type::getInt32Ty(Context);
        Value* obj8 = Builder.CreateBitCast(obj, Type::getInt8PtrTy(Context));
        Value* tidAddr = Builder.CreateBitCast(
            Builder.CreateGEP(i8, obj8, ConstantInt::get(Type::getInt64Ty(Context), -4)),
            PointerType::getUnqual(i32));
        Value* tid = Builder.CreateLoad(i32, tidAddr, "iface_tid");

        Function* fn = Builder.GetInsertBlock()->getParent();
        BasicBlock* noneBB  = BasicBlock::Create(Context, "iface_none", fn);
        BasicBlock* mergeBB = BasicBlock::Create(Context, "iface_merge", fn);
        SwitchInst* sw = Builder.CreateSwitch(tid, noneBB, (unsigned)impls.size());
        std::vector<std::pair<BasicBlock*, Value*>> results;
        for (const auto& [name, f] : impls) {
            BasicBlock* bb = BasicBlock::Create(Context, "iface_" + name, fn);
            sw->addCase(Builder.getInt32(structGen->objectTypeId(name)), bb);
            Builder.SetInsertPoint(bb);
            std::vector<Value*> args = {Builder.CreateBitCast(obj, f->getFunctionType()->getParamType(0))};
            for (size_t i = 0; i < rawArgs.size(); i++)
                args.push_back(i + 1 < f->arg_size()
                    ? coerce(rawArgs[i], f->getFunctionType()->getParamType(i + 1)) : rawArgs[i]);
            Value* r = Builder.CreateCall(f, args);
            if (!isVoid) results.push_back({Builder.GetInsertBlock(), coerce(r, retTy)});
            Builder.CreateBr(mergeBB);
        }
        Builder.SetInsertPoint(noneBB);
        FunctionCallee thrower = TheModule->getOrInsertFunction("quirk_throw_exception",
            Type::getVoidTy(Context), Type::getInt8PtrTy(Context), Type::getInt8PtrTy(Context));
        Builder.CreateCall(thrower, {Builder.CreateGlobalStringPtr("TypeError"),
            Builder.CreateGlobalStringPtr("value doesn't implement " + iface + "." + method + "()")});
        Builder.CreateUnreachable();

        Builder.SetInsertPoint(mergeBB);
        if (isVoid) return nullptr;
        PHINode* phi = Builder.CreatePHI(retTy, (unsigned)results.size(), "iface_r");
        for (auto& [bb, v] : results) phi->addIncoming(v, bb);
        return phi;
    }

    // `x.m(args)` where x is an untyped value (a plain List's element, a
    // Map.get result) and String has no `m`: dispatch on the value's runtime
    // type over every struct with a method `m` taking that many arguments.
    // The result is boxed (Sema typed the call Any). nullptr: no struct has
    // such a method (the caller keeps its old String treatment).
    // The AST of method `f` when every parameter after the first `given`
    // (not counting `self`) has a default value; else nullptr.
    FunctionNode* dynDefaults(Function* f, size_t given) {
        auto it = functionDeclarations.find(f->getName().str());
        if (it == functionDeclarations.end()) return nullptr;
        FunctionNode* node = it->second;
        size_t off = (!node->parameters.empty() && node->parameters[0].name == "self") ? 1 : 0;
        if (node->parameters.size() - off != f->arg_size() - 1) return nullptr;
        for (size_t i = given + off; i < node->parameters.size(); i++)
            if (!node->parameters[i].defaultValue) return nullptr;
        return node;
    }

    Value* emitDynamicDispatch(const std::string& method, Value* obj, CallNode* call,
                               BasicBlock* fallback = nullptr,
                               std::vector<Type*>* returnTypes = nullptr) {
        std::vector<std::pair<std::string, Function*>> impls;
        for (const auto& [name, st] : StructTypes) {
            if (!structGen->isVtableEligible(name)) continue;
            std::function<Function*(const std::string&)> find = [&](const std::string& c) -> Function* {
                std::string fn = (method.rfind("__", 0) == 0) ? c + method : c + "_" + method;
                if (Function* f = TheModule->getFunction(fn)) return f;
                if (Function* f = resolveFunction(fn)) return f;
                if (structHierarchy.count(c))
                    for (const auto& p : structHierarchy[c])
                        if (Function* f = find(p)) return f;
                return nullptr;
            };
            if (Function* f = find(name)) {
                // Only methods on real struct objects: the primitives (Int,
                // Double, Bool) are registered as structs too, but their
                // `self` is a raw number, not something a pointer can be.
                Type* selfTy = f->arg_size() > 0 ? f->getFunctionType()->getParamType(0) : nullptr;
                if (!selfTy || !selfTy->isPointerTy() || !selfTy->getPointerElementType()->isStructTy()) continue;
                if (f->arg_size() == call->args.size() + 1 ||
                    (f->arg_size() > call->args.size() + 1 && dynDefaults(f, call->args.size()) != nullptr))
                    impls.push_back({name, f});
            }
        }
        if (impls.empty()) return nullptr;
        std::sort(impls.begin(), impls.end());
        if (returnTypes)
            for (const auto& impl : impls) returnTypes->push_back(impl.second->getReturnType());

        Type* i8p = Type::getInt8PtrTy(Context);
        Type* i32 = Type::getInt32Ty(Context);
        std::vector<Value*> rawArgs;
        for (const auto& a : call->args) rawArgs.push_back(handleExpression(a.value.get()));
        obj = Builder.CreateBitCast(obj, i8p);
        obj = Builder.CreateCall(TheModule->getOrInsertFunction("quirk_unwrap_any_obj", i8p, i8p), {obj}, "dyn_obj");
        FunctionCallee typeOf = TheModule->getOrInsertFunction("quirk_type_id_of", i32, i8p);
        Value* tid = Builder.CreateCall(typeOf, {obj}, "dyn_tid");

        Function* fn = Builder.GetInsertBlock()->getParent();
        BasicBlock* noneBB  = BasicBlock::Create(Context, "dyn_none", fn);
        BasicBlock* mergeBB = BasicBlock::Create(Context, "dyn_merge", fn);
        SwitchInst* sw = Builder.CreateSwitch(tid, noneBB, (unsigned)impls.size());
        std::vector<std::pair<BasicBlock*, Value*>> results;
        for (const auto& [name, f] : impls) {
            BasicBlock* bb = BasicBlock::Create(Context, "dyn_" + name, fn);
            sw->addCase(Builder.getInt32(structGen->objectTypeId(name)), bb);
            Builder.SetInsertPoint(bb);
            std::vector<Value*> args = {Builder.CreateBitCast(obj, f->getFunctionType()->getParamType(0))};
            for (size_t i = 0; i < rawArgs.size(); i++) {
                Value* v = rawArgs[i];
                Type* want = f->getFunctionType()->getParamType(i + 1);
                if (v && v->getType() != want) v = quirk::coerceToType(v, want, Context, Builder, TheModule.get());
                args.push_back(v);
            }
            // Trailing parameters the call left out: their default values.
            if (args.size() < f->arg_size()) {
                FunctionNode* node = dynDefaults(f, rawArgs.size());
                size_t off = (!node->parameters.empty() && node->parameters[0].name == "self") ? 1 : 0;
                for (size_t i = args.size(); i < f->arg_size(); i++) {
                    Value* v = handleExpression(node->parameters[i - 1 + off].defaultValue.get());
                    Type* want = f->getFunctionType()->getParamType(i);
                    if (v && v->getType() != want) v = quirk::coerceToType(v, want, Context, Builder, TheModule.get());
                    args.push_back(v);
                }
            }
            Value* r = Builder.CreateCall(f, args);
            Value* boxed = f->getReturnType()->isVoidTy()
                ? (Value*)ConstantPointerNull::get(cast<PointerType>(i8p)) : boxToVoidPtr(r);
            results.push_back({Builder.GetInsertBlock(), boxed});
            Builder.CreateBr(mergeBB);
        }
        Builder.SetInsertPoint(noneBB);
        if (fallback) {
            Builder.CreateBr(fallback);           // not one of those structs: caller's String path
        } else {
            FunctionCallee thrower = TheModule->getOrInsertFunction("quirk_throw_exception",
                Type::getVoidTy(Context), i8p, i8p);
            Builder.CreateCall(thrower, {Builder.CreateGlobalStringPtr("TypeError"),
                Builder.CreateGlobalStringPtr("value has no method " + method + "() (it isn't one of the structs that define it)")});
            Builder.CreateUnreachable();
        }

        Builder.SetInsertPoint(mergeBB);
        PHINode* phi = Builder.CreatePHI(i8p, (unsigned)results.size(), "dyn_r");
        for (auto& [bb, v] : results) phi->addIncoming(v, bb);
        return phi;
    }

    // `x.field` where x is an untyped value (a Callable's result, Map.get,
    // a plain List's element): switch on its runtime type over every struct
    // with that field and load it. `semaType` is what Sema typed the read
    // (the field's type when all those structs agree, else "Any"); the
    // result has that type, or is boxed for "Any". nullptr: no struct here
    // has the field.
    Value* emitDynamicField(const std::string& field, Value* obj, const std::string& semaType) {
        std::vector<std::string> owners;
        for (const auto& [name, st] : StructTypes) {
            // Exceptions aren't vtable-eligible but have type ids too —
            // `err.message` on an untyped exception (an error handler's
            // parameter) read nothing (or crashed).
            bool exc = structGen->inheritsFrom(name, "Exception") && structGen->typeIds().count(name);
            if ((structGen->isVtableEligible(name) || exc) && structGen->hasField(name, field)) owners.push_back(name);
        }
        // Exceptions the runtime throws carry QT_EXCEPTION, with Exception's layout.
        bool runtimeExc = StructTypes.count("Exception") && !StructTypes["Exception"]->isOpaque() &&
                          structGen->hasField("Exception", field);
        if (owners.empty() && !runtimeExc) return nullptr;
        std::sort(owners.begin(), owners.end());

        Type* i8p = Type::getInt8PtrTy(Context);
        Type* i32 = Type::getInt32Ty(Context);
        obj = Builder.CreateBitCast(obj, i8p);
        // (`x: Any = Holder()` keeps the struct in an Any box: its fields are the struct's.)
        obj = Builder.CreateCall(TheModule->getOrInsertFunction("quirk_unwrap_any_obj", i8p, i8p), {obj}, "dynf_obj");
        FunctionCallee typeOf = TheModule->getOrInsertFunction("quirk_type_id_of", i32, i8p);
        Value* tid = Builder.CreateCall(typeOf, {obj}, "dynf_tid");

        Function* fn = Builder.GetInsertBlock()->getParent();
        BasicBlock* noneBB  = BasicBlock::Create(Context, "dynf_none", fn);
        BasicBlock* mergeBB = BasicBlock::Create(Context, "dynf_merge", fn);
        SwitchInst* sw = Builder.CreateSwitch(tid, noneBB, (unsigned)owners.size());
        std::vector<std::pair<BasicBlock*, Value*>> results;
        for (const auto& name : owners) {
            BasicBlock* bb = BasicBlock::Create(Context, "dynf_" + name, fn);
            sw->addCase(Builder.getInt32(structGen->objectTypeId(name)), bb);
            Builder.SetInsertPoint(bb);
            Value* typed = Builder.CreateBitCast(obj, PointerType::getUnqual(StructTypes[name]));
            Value* v = structGen->generateMemberAccess(typed, field);
            results.push_back({Builder.GetInsertBlock(), v});
        }
        // Exceptions the runtime throws (QT_EXCEPTION) share Exception's layout.
        if (runtimeExc) {
            BasicBlock* bb = BasicBlock::Create(Context, "dynf_rt_exception", fn);
            sw->addCase(Builder.getInt32(9 /* QT_EXCEPTION */), bb);
            Builder.SetInsertPoint(bb);
            Value* typed = Builder.CreateBitCast(obj, PointerType::getUnqual(StructTypes["Exception"]));
            results.push_back({Builder.GetInsertBlock(), structGen->generateMemberAccess(typed, field)});
        }
        // One LLVM type across the cases: use it as is; else box them all.
        bool same = true;
        for (auto& r : results) same = same && r.second && r.second->getType() == results[0].second->getType();
        Type* want = semaType == "Any" ? nullptr : typeGen->getLLVMType(semaType);
        bool direct = same && results[0].second && (!want || results[0].second->getType() == want) && semaType != "Any";
        for (auto& r : results) {
            Builder.SetInsertPoint(r.first);
            if (!direct) {
                r.second = r.second ? boxToVoidPtr(r.second) : (Value*)ConstantPointerNull::get(cast<PointerType>(i8p));
                if (r.second->getType() != i8p) r.second = Builder.CreateBitCast(r.second, i8p);
            }
            r.first = Builder.GetInsertBlock();
            Builder.CreateBr(mergeBB);
        }
        Builder.SetInsertPoint(noneBB);
        FunctionCallee thrower = TheModule->getOrInsertFunction("quirk_throw_exception",
            Type::getVoidTy(Context), i8p, i8p);
        Value* isNull = Builder.CreateICmpEQ(obj, ConstantPointerNull::get(cast<PointerType>(i8p)));
        Value* msg = Builder.CreateSelect(isNull,
            Builder.CreateGlobalStringPtr("null has no field '" + field + "' (use ?. to allow null)"),
            Builder.CreateGlobalStringPtr("value has no field '" + field + "' (it isn't one of the structs that define it)"));
        Builder.CreateCall(thrower, {Builder.CreateGlobalStringPtr("TypeError"), msg});
        Builder.CreateUnreachable();

        Builder.SetInsertPoint(mergeBB);
        Type* phiTy = direct ? results[0].second->getType() : i8p;
        PHINode* phi = Builder.CreatePHI(phiTy, (unsigned)results.size(), "dynf_r");
        for (auto& [bb, v] : results) phi->addIncoming(v, bb);
        if (!direct && want && semaType != "Any") return emitUnboxToType(phi, want);
        return phi;
    }

    // Append the default values of a constructor's missing trailing
    // arguments (its own __init, or the nearest inherited one).
    // The arguments for constructor call `Type(...)`: positional ones in
    // order, `name=value` ones matched to __init's parameter names, and
    // defaults for the rest. (Named arguments used to be taken as
    // positional, so `App("t", 1, 2, headless=true)` passed `true` as the
    // 4th parameter.)
    std::vector<Value*> constructorArgs(const std::string& type, CallNode* call) {
        std::vector<Value*> args;
        bool anyNamed = false;
        for (auto& a : call->args) anyNamed = anyNamed || !a.name.empty();
        FunctionNode* init = nullptr;
        for (std::string c = type; !c.empty(); ) {
            auto it = functionDeclarations.find(c + "__init");
            if (it != functionDeclarations.end()) { init = it->second; break; }
            c = (structHierarchy.count(c) && !structHierarchy[c].empty()) ? structHierarchy[c][0] : "";
        }
        if (!anyNamed || !init) {
            for (auto& a : call->args) args.push_back(handleExpression(a.value.get()));
            fillConstructorDefaults(type, args);
            return args;
        }
        const auto& params = init->parameters;
        std::vector<Value*> slots(params.size(), nullptr);
        size_t next = 0;
        for (auto& a : call->args) {
            size_t idx = params.size();
            if (a.name.empty()) {
                while (next < params.size() && slots[next]) next++;
                idx = next;
            } else {
                for (size_t i = 0; i < params.size(); i++)
                    if (params[i].name == a.name) { idx = i; break; }
                if (idx == params.size())
                    fatalError(type + "() has no parameter '" + a.name + "'", call->line, call->col);
            }
            if (idx >= params.size())
                fatalError("too many arguments for " + type + "()", call->line, call->col);
            if (slots[idx])
                fatalError(type + "() got parameter '" + params[idx].name + "' twice", call->line, call->col);
            slots[idx] = handleExpression(a.value.get());
        }
        for (size_t i = 0; i < params.size(); i++) {
            if (!slots[i]) {
                if (!params[i].defaultValue)
                    fatalError(type + "() is missing argument '" + params[i].name + "'", call->line, call->col);
                slots[i] = handleExpression(params[i].defaultValue.get());
            }
            args.push_back(slots[i]);
        }
        return args;
    }

    void fillConstructorDefaults(const std::string& type, std::vector<Value*>& args) {
        std::string initName = type + "__init";
        std::string currentType = type;
        while (!functionDeclarations.count(initName) && structHierarchy.count(currentType) &&
               !structHierarchy[currentType].empty()) {
            currentType = structHierarchy[currentType][0];
            initName = currentType + "__init";
        }
        if (!functionDeclarations.count(initName)) return;
        FunctionNode* funcNode = functionDeclarations[initName];
        // `self` is already stripped from the parameters by the parser.
        for (size_t i = args.size(); i < funcNode->parameters.size(); i++)
            if (funcNode->parameters[i].defaultValue)
                args.push_back(handleExpression(funcNode->parameters[i].defaultValue.get()));
    }

    // `self` / `super` can't be null: no check for them.
    static bool isSelfRef(Node* n) {
        auto lit = dynamic_cast<LiteralNode*>(n);
        return lit && (lit->value == "self" || lit->value == "super");
    }

    // A null struct before `.m()` / `.f` / `.f = v`: NullError, not a SIGSEGV.
    void guardReceiver(Node* objectNode, Value* objPtr, const std::string& verb, const std::string& member) {
        if (!objPtr || isSelfRef(objectNode)) return;
        if (auto call = dynamic_cast<CallNode*>(objectNode))
            if (auto lit = dynamic_cast<LiteralNode*>(call->callee.get()))
                if (lit->value == "super") return;
        std::string t = structGen->structNameOf(objPtr);
        size_t cut = t.find("_in_");
        if (cut != std::string::npos) t = t.substr(0, cut);
        structGen->guardNotNull(objPtr, verb + " '" + t + "." + member + "'");
    }

    Value* handleCall(CallNode* call) 
    {
        // `task.done()` / `.cancel()` / `.wait(ms)` (Sema set taskMethod).
        if (!call->taskMethod.empty()) {
            auto* mem = dynamic_cast<MemberAccessNode*>(call->callee.get());
            Type* i8p = Type::getInt8PtrTy(Context);
            Type* i32 = Type::getInt32Ty(Context);
            Type* i64 = Type::getInt64Ty(Context);
            Value* task = mem ? handleExpression(mem->object.get()) : nullptr;
            if (!task) return nullptr;
            task = boxToVoidPtr(task);
            if (call->taskMethod == "cancel") {
                Builder.CreateCall(TheModule->getOrInsertFunction("quirk_task_cancel", Type::getVoidTy(Context), i8p), {task});
                return nullptr;
            }
            Value* r;
            if (call->taskMethod == "wait") {
                Value* ms = handleExpression(call->args[0].value.get());
                if (ms->getType() != i64) ms = quirk::coerceToType(ms, i64, Context, Builder, TheModule.get());
                r = Builder.CreateCall(TheModule->getOrInsertFunction("quirk_task_wait", i32, i8p, i64), {task, ms});
            } else {
                r = Builder.CreateCall(TheModule->getOrInsertFunction("quirk_task_done", i32, i8p), {task});
            }
            return Builder.CreateICmpNE(r, ConstantInt::get(i32, 0), "task_" + call->taskMethod);
        }
        if (auto lit = dynamic_cast<LiteralNode*>(call->callee.get())) {
            if (auto fa = functionAliasVars.find(lit->value); fa != functionAliasVars.end()) {
                const std::string alias = lit->value;
                lit->value = fa->second;
                Value* r = handleCall(call);
                lit->value = alias;
                return r;
            }
        }
        if (auto lit = dynamic_cast<LiteralNode*>(call->callee.get())) {
            if (verbose) std::cerr << "[Codegen]     handleCall: callee = " << lit->value << "\n";

            // `async define` wrapper: start the body as a task (core/task.c).
            if (lit->value == "__quirk_spawn" && call->args.size() == 1) {
                Type* i8p = Type::getInt8PtrTy(Context);
                Value* fn = handleExpression(call->args[0].value.get());
                if (!fn) return nullptr;
                FunctionCallee spawnFn = TheModule->getOrInsertFunction("quirk_task_spawn", i8p, i8p);
                return Builder.CreateCall(spawnFn, {Builder.CreateBitCast(fn, i8p)}, "task");
            }
            // `await x`: wait for a task (or a list of them), then unbox the
            // value to the type Sema gave it.
            if (lit->value == "__await" && call->args.size() == 1) {
                Type* i8p = Type::getInt8PtrTy(Context);
                Value* v = handleExpression(call->args[0].value.get());
                if (!v) return nullptr;
                FunctionCallee awaitFn = TheModule->getOrInsertFunction("quirk_task_await", i8p, i8p);
                Value* raw = Builder.CreateCall(awaitFn, {boxToVoidPtr(v)}, "awaited");
                const std::string& t = call->awaitType;
                if (t.empty() || t == "Any" || t == "void") return raw;
                if (t == "List" || t.rfind("List[", 0) == 0)
                    return Builder.CreateBitCast(raw, typeGen->getLLVMType("List"));
                return unboxLambdaParam(raw, t);
            }

            // --- FIXED: Super keyword codegen ---
            if (lit->value == "super") {
                Value* selfVal = varGen->resolveVariable("self");
                if (!selfVal || structHierarchy[currentCodegenClass].empty()) return nullptr;
                std::string parentName = structHierarchy[currentCodegenClass][0];
                return Builder.CreateBitCast(selfVal, PointerType::getUnqual(StructTypes[parentName]));
            }
            // ----------------------------------
            
            if (builtinGen->isBuiltin(lit->value)) {
                // User-defined function with the same name overrides the builtin
                Function* override = resolveFunction(lit->value, currentCodegenClass);
                if (!override)
                    return builtinGen->handleBuiltin(lit->value, call, [this](Node* n) { return this->handleExpression(n); });
                // Fall through to normal function dispatch below
            }

            // Backed-enum value lookup: `Gender("Male")` lowers to a
            // runtime helper call against the packed values blob. Sema
            // already validated arity and argument type, so codegen just
            // wires the IR. Result is the ordinal (i32), which is the
            // same shape as `Gender.Male` — both flow through the rest
            // of codegen identically.
            if (backedEnums.count(lit->value) && !call->args.empty()) {
                const BackedEnumInfo& info = backedEnums[lit->value];
                Value* query = handleExpression(call->args[0].value.get());
                Type* i32 = Type::getInt32Ty(Context);
                Type* i8p = Type::getInt8PtrTy(Context);
                GlobalVariable* packedGv = TheModule->getNamedGlobal("__" + lit->value + "_packed");
                GlobalVariable* nameGv   = TheModule->getNamedGlobal("__" + lit->value + "_name");
                Value* packedPtr = Builder.CreateBitCast(packedGv, i8p);
                Value* namePtr   = Builder.CreateBitCast(nameGv,   i8p);
                Value* count     = ConstantInt::get(i32, info.values.size());

                if (info.backingType == "Int") {
                    Type* i64 = Type::getInt64Ty(Context);
                    FunctionCallee fn = TheModule->getOrInsertFunction(
                        "quirk_enum_lookup_int",
                        FunctionType::get(i32, {i64, i8p, i32, i8p}, false));
                    // Coerce a boxed-int (i8*) query to Int if needed.
                    if (query->getType()->isPointerTy())
                        query = quirk::decodeUntypedInt(Context, TheModule.get(), Builder, query);
                    else
                        query = Builder.CreateSExtOrTrunc(query, i64);
                    return Builder.CreateCall(fn, {query, packedPtr, count, namePtr});
                }
                if (info.backingType == "Double") {
                    Type* dbl = Type::getDoubleTy(Context);
                    FunctionCallee fn = TheModule->getOrInsertFunction(
                        "quirk_enum_lookup_double",
                        FunctionType::get(i32, {dbl, PointerType::getUnqual(dbl), i32, i8p}, false));
                    // Coerce Int → Double if the user passed an int literal.
                    if (query->getType()->isIntegerTy())
                        query = Builder.CreateSIToFP(query, dbl);
                    Value* packedD = Builder.CreateBitCast(packedGv, PointerType::getUnqual(dbl));
                    return Builder.CreateCall(fn, {query, packedD, count, namePtr});
                }
                // String backing
                FunctionCallee fn = TheModule->getOrInsertFunction(
                    "quirk_enum_lookup_str",
                    FunctionType::get(i32,
                        {PointerType::getUnqual(StructTypes["String"]), i8p, i32, i8p}, false));
                // String literals come in as String*; opaque i8* (e.g.
                // a Callable return) gets unboxed first.
                if (query->getType()->isPointerTy() &&
                    query->getType()->getPointerElementType()->isIntegerTy(8)) {
                    Function* opaqueToStr = TheModule->getFunction("quirk_opaque_to_string");
                    if (!opaqueToStr) {
                        FunctionType* ft = FunctionType::get(
                            PointerType::getUnqual(StructTypes["String"]), {i8p}, false);
                        opaqueToStr = Function::Create(ft, Function::ExternalLinkage,
                                                       "quirk_opaque_to_string", TheModule.get());
                    }
                    query = Builder.CreateCall(opaqueToStr, {query});
                }
                return Builder.CreateCall(fn, {query, packedPtr, count, namePtr});
            }

            // `Int(x)` / `Double(x)`: a conversion (Python's int() / float()).
            // These used to allocate an empty Int / Double "object" and
            // ignore x — an internal compiler error once the value was used.
            if ((lit->value == "Int" || lit->value == "Double") && call->args.size() == 1 &&
                call->args[0].name.empty() && !call->args[0].isSpread) {
                if (Value* conv = emitNumericConversion(lit->value == "Int", call->args[0].value.get()))
                    return conv;
            }
            // `Bool(x)`: x's truthiness, as `if x` reads it — a boxed false
            // (a Map value, an Any parameter) is false. It used to build an
            // empty Bool "object": always true, or invalid IR at top level.
            if (lit->value == "Bool" && call->args.size() == 1 &&
                call->args[0].name.empty() && !call->args[0].isSpread) {
                Value* v = handleExpression(call->args[0].value.get());
                if (v) return flowGen->toBool(v);
            }
            // `Callable(x)`: x itself as a Callable — one already passes
            // through, an untyped one (an Any boxing a Callable, a struct's
            // callable field read dynamically) is unwrapped, null stays
            // null, anything else raises TypeError. It used to build a new
            // Callable with x's pointer in its fn slot: calling it crashed.
            if (lit->value == "Callable" && call->args.size() == 1 &&
                call->args[0].name.empty() && !call->args[0].isSpread && StructTypes.count("Callable")) {
                Value* v = handleExpression(call->args[0].value.get());
                if (v && v->getType()->isPointerTy()) {
                    Type* callablePtrTy = PointerType::getUnqual(StructTypes["Callable"]);
                    if (v->getType() == callablePtrTy) return v;
                    Type* i8p = Type::getInt8PtrTy(Context);
                    FunctionCallee to = TheModule->getOrInsertFunction("quirk_to_callable", i8p, i8p);
                    Value* raw = Builder.CreateCall(to, {Builder.CreateBitCast(v, i8p)}, "as_callable");
                    return Builder.CreateBitCast(raw, callablePtrTy);
                }
            }

            if (StructTypes.count(lit->value)) {
                std::vector<Value*> args = constructorArgs(lit->value, call);
                return structGen->allocateAndInit(lit->value, args);
            }

            // v3.6.0: cross-package overload disambiguation. When two
            // packages export the same top-level function name (e.g.
            // `html.input` and `console.input`), Sema's `lookupTopLevel`
            // picks the right candidate at type-check time and stamps
            // its linkage name onto the CallNode. Codegen's
            // `functionDeclarations` map is last-write-wins by name —
            // honour Sema's choice when present, fall back to the
            // historical name-based lookup otherwise.
            Function* func = nullptr;
            if (!call->resolvedLinkageName.empty()) {
                func = TheModule->getFunction(call->resolvedLinkageName);
            }
            if (!func) func = resolveFunction(lit->value, currentCodegenClass);
            // A local Callable shadows a top-level function of the same
            // name: inside typing's `Option.map(self, f: Callable)`,
            // `f(v)` must call the parameter, not a user's global
            // `define f(...)` (which got called with the wrong args).
            if (func && varGen->hasLocal(lit->value)) {
                Value* local = varGen->resolveVariable(lit->value);
                if (local && local->getType()->isPointerTy() &&
                    local->getType()->getPointerElementType()->isStructTy() &&
                    cast<StructType>(local->getType()->getPointerElementType()) == StructTypes["Callable"])
                    func = nullptr;
            }
            if (func) return generateGlobalCall(func, call);

            // Check if identifier resolves to a Callable variable (lambda stored in variable)
            if (varGen->exists(lit->value)) {
                Value* val = varGen->resolveVariable(lit->value);
                if (val && val->getType()->isPointerTy() &&
                    val->getType()->getPointerElementType()->isStructTy()) {
                    StructType* st = cast<StructType>(val->getType()->getPointerElementType());
                    if (st == StructTypes["Callable"]) {
                        std::vector<Value*> argVals;
                        for (auto& a : call->args) argVals.push_back(handleExpression(a.value.get()));

                        // Bundle variadic tail into a List. Elements need to
                        // survive a round-trip through the i8* List slots
                        // and be readable by `quirk_opaque_to_string` at the
                        // other end — that requires an Any* wrap (not a raw
                        // bit-reinterpretation, which would crash for double
                        // and lose type info for bool). emitBox wraps each
                        // value in the right Any_box_* variant.
                        bool facts = callableFactsApply(lit->value);
                        int varStart = (facts && variadicCallableStart.count(lit->value))
                                       ? variadicCallableStart.at(lit->value) : -1;
                        if (varStart >= 0 && (int)argVals.size() > varStart) {
                            std::vector<Value*> tail;
                            for (size_t i = (size_t)varStart; i < argVals.size(); i++)
                                tail.push_back(emitBox(argVals[i]));
                            argVals.erase(argVals.begin() + varStart, argVals.end());
                            Value* bundled = structGen->createListFromValues(tail);
                            argVals.push_back(bundled);
                        }

                        Value* raw = emitCallableCall(val, argVals);
                        // Unbox the result based on the tracked return type
                        std::string retType = (facts && callableReturnTypes.count(lit->value))
                                              ? callableReturnTypes.at(lit->value) : "";
                        if (retType == "Int" || retType == "Int32") {
                            Value* n = quirk::decodeUntypedInt(Context, TheModule.get(), Builder, raw);
                            return retType == "Int32" ? Builder.CreateTrunc(n, Type::getInt32Ty(Context)) : n;
                        }
                        // A lambda boxes what it returns (boxToVoidPtr: Any_box_bool /
                        // Any_box_double): unbox it the same way its parameters are.
                        // `!= null` read a boxed false as true (`if f() == true` with
                        // f returning false), and the pointer's bits aren't a Double.
                        if (retType == "Bool" || retType == "Double" || retType == "Float")
                            return unboxLambdaParam(raw, retType);
                        if (!retType.empty() && StructTypes.count(retType))
                            return Builder.CreateBitCast(raw, PointerType::getUnqual(StructTypes[retType]));
                        return raw;
                    }
                }
            }

            // An untyped variable (a plain List's element, a Map.get result,
            // an Any parameter) called like a function: it's a Callable at
            // runtime, or a TypeError.
            if (varGen->exists(lit->value) && StructTypes.count("Callable")) {
                Value* val = varGen->resolveVariable(lit->value);
                if (val && val->getType()->isPointerTy() &&
                    val->getType()->getPointerElementType()->isIntegerTy(8)) {
                    Type* i8p = Type::getInt8PtrTy(Context);
                    FunctionCallee expect = TheModule->getOrInsertFunction("quirk_expect_callable", i8p, i8p);
                    Value* fnPtr = Builder.CreateCall(expect, {val});
                    fnPtr = Builder.CreateBitCast(fnPtr, PointerType::getUnqual(StructTypes["Callable"]));
                    std::vector<Value*> argVals;
                    for (auto& a : call->args) argVals.push_back(handleExpression(a.value.get()));
                    return emitCallableCall(fnPtr, argVals);
                }
            }

            fatalError("Unknown function '" + lit->value + "'", call->line, call->col);
        }

        if (auto member = dynamic_cast<MemberAccessNode*>(call->callee.get())) {

            // v2.3.1+: enum accessor methods. Recognised here BEFORE
            // the lit/object literal check, so chained shapes like
            // `Gender.Male.ordinal()` work alongside `g.ordinal()`.
            // Codegen reuses the existing MemberAccess expression
            // handlers for the property cases — we just evaluate
            // the callee as if it were a bare property access.
            // `name()` has no MemberAccess handler so it's
            // synthesised inline via the existing `__<Enum>_str`.
            {
                static const std::set<std::string> enumAccessors = {
                    "value", "name", "ordinal",
                    "values", "names", "variants"
                };
                // Taken on any receiver, the shortcut hid struct methods with
                // these names: `shape.name()` read a field `name` instead of
                // calling the method. When some struct or interface declares
                // the method, only a receiver known to be an enum takes it.
                bool knownEnum = false;
                if (auto* el = dynamic_cast<LiteralNode*>(member->object.get()))
                    knownEnum = varEnumTypes.count(el->value) || enumVariants.count(el->value);
                else if (auto* em = dynamic_cast<MemberAccessNode*>(member->object.get()))
                    if (auto* eml = dynamic_cast<LiteralNode*>(em->object.get()))
                        knownEnum = enumVariants.count(eml->value) > 0;
                bool userMethod = false;
                if (!knownEnum && enumAccessors.count(member->memberName)) {
                    for (const auto& [sn, parents] : declaredParents)
                        if (TheModule->getFunction(sn + "_" + member->memberName)) { userMethod = true; break; }
                    for (const auto& [in, ms] : interfaceMethods)
                        if (ms.count(member->memberName)) { userMethod = true; break; }
                }
                if (call->args.empty() && enumAccessors.count(member->memberName) && !userMethod) {
                    if (member->memberName == "name") {
                        std::string enumName;
                        if (auto* nameLit = dynamic_cast<LiteralNode*>(member->object.get())) {
                            auto it = varEnumTypes.find(nameLit->value);
                            if (it != varEnumTypes.end()) enumName = it->second;
                            else if (enumVariants.count(nameLit->value)) enumName = nameLit->value;
                        } else if (auto* innerMem = dynamic_cast<MemberAccessNode*>(member->object.get())) {
                            if (auto* innerLit = dynamic_cast<LiteralNode*>(innerMem->object.get())) {
                                if (enumVariants.count(innerLit->value)) enumName = innerLit->value;
                            }
                        }
                        if (!enumName.empty()) {
                            Value* ordinal = handleExpression(member->object.get());
                            if (ordinal->getType()->isPointerTy())
                                ordinal = Builder.CreateTrunc(quirk::decodeUntypedInt(Context, TheModule.get(), Builder, ordinal),
                                                              Type::getInt32Ty(Context));
                            Function* strFn = TheModule->getFunction("__" + enumName + "_str");
                            if (strFn) return Builder.CreateCall(strFn, {ordinal});
                        }
                    }
                    return handleExpression(call->callee.get());
                }
            }

            if (auto lit = dynamic_cast<LiteralNode*>(member->object.get())) {
                if (verbose) std::cerr << "[Codegen]     handleCall: " << lit->value << "." << member->memberName << "\n";

                // `EnumName.parse(value)` — safe lookup. Returns
                // i8* (boxed-int Any on hit, null on miss). Sema
                // typed this as `EnumName?` so the caller's `case
                // null` / `??` machinery picks it up correctly.
                if (member->memberName == "parse" && backedEnums.count(lit->value)
                                                 && !call->args.empty()) {
                    const BackedEnumInfo& info = backedEnums[lit->value];
                    Value* query = handleExpression(call->args[0].value.get());
                    Type* i32 = Type::getInt32Ty(Context);
                    Type* i8p = Type::getInt8PtrTy(Context);
                    GlobalVariable* packedGv = TheModule->getNamedGlobal("__" + lit->value + "_packed");
                    Value* count = ConstantInt::get(i32, info.values.size());

                    if (info.backingType == "Int") {
                        Type* i64 = Type::getInt64Ty(Context);
                        FunctionCallee fn = TheModule->getOrInsertFunction(
                            "quirk_enum_parse_int",
                            FunctionType::get(i8p, {i64, PointerType::getUnqual(i64), i32}, false));
                        if (query->getType()->isPointerTy())
                            query = quirk::decodeUntypedInt(Context, TheModule.get(), Builder, query);
                        else
                            query = Builder.CreateSExtOrTrunc(query, i64);
                        Value* packedPtr = Builder.CreateBitCast(packedGv, PointerType::getUnqual(i64));
                        return Builder.CreateCall(fn, {query, packedPtr, count});
                    }
                    if (info.backingType == "Double") {
                        Type* dbl = Type::getDoubleTy(Context);
                        FunctionCallee fn = TheModule->getOrInsertFunction(
                            "quirk_enum_parse_double",
                            FunctionType::get(i8p, {dbl, PointerType::getUnqual(dbl), i32}, false));
                        if (query->getType()->isIntegerTy())
                            query = Builder.CreateSIToFP(query, dbl);
                        Value* packedPtr = Builder.CreateBitCast(packedGv, PointerType::getUnqual(dbl));
                        return Builder.CreateCall(fn, {query, packedPtr, count});
                    }
                    // String backing
                    FunctionCallee fn = TheModule->getOrInsertFunction(
                        "quirk_enum_parse_str",
                        FunctionType::get(i8p,
                            {PointerType::getUnqual(StructTypes["String"]),
                             i8p, i32}, false));
                    // Unbox opaque i8* → String* if needed.
                    if (query->getType()->isPointerTy() &&
                        query->getType()->getPointerElementType()->isIntegerTy(8)) {
                        Function* opaqueToStr = TheModule->getFunction("quirk_opaque_to_string");
                        if (!opaqueToStr) {
                            FunctionType* ft = FunctionType::get(
                                PointerType::getUnqual(StructTypes["String"]), {i8p}, false);
                            opaqueToStr = Function::Create(ft, Function::ExternalLinkage,
                                                           "quirk_opaque_to_string", TheModule.get());
                        }
                        query = Builder.CreateCall(opaqueToStr, {query});
                    }
                    Value* packedPtr = Builder.CreateBitCast(packedGv, i8p);
                    return Builder.CreateCall(fn, {query, packedPtr, count});
                }

                // Module-call routing must yield to local-variable scope.
                // Without this, importing a module whose name shadows a
                // function parameter (e.g. `use prompt` in a script that
                // also calls `console.input(prompt: String)`) makes every
                // `prompt.length()` inside that function route to "the
                // prompt module's length()" — there is no such function,
                // and the user gets a confusing "Unknown function" error.
                // Locals always win.
                bool litIsLocal = varGen->exists(lit->value);
                if (!litIsLocal && activeModuleAliases.count(lit->value)) {
                    std::string memberName = member->memberName;
                    if (StructTypes.count(memberName)) {
                        // `socket.Socket()` needs its defaults like `Socket()` —
                        // without them __init got too few operands (malformed IR).
                        std::vector<Value*> args = constructorArgs(memberName, call);
                        return structGen->allocateAndInit(memberName, args);
                    }

                    // Disambiguate via the module index first — if `csv.write`
                    // and `audio.write` both exist, the bare-name lookup picks
                    // whichever was registered last. Module-keyed lookup picks
                    // the right one.
                    Function* func = nullptr;
                    if (!call->resolvedLinkageName.empty())       // Sema's pick (see Sema)
                        func = TheModule->getFunction(call->resolvedLinkageName);
                    const std::string& modName = activeModuleAliases[lit->value];
                    // The alias records the dotted module (`encoding.hex`);
                    // the index keys use the parser's `Encoding_Hex` /
                    // `encoding_hex`. The dotted form never matched, so
                    // `hex.encode` fell back to the bare name and called
                    // whichever `encode` was loaded last (base64's).
                    std::string underscored = modName;
                    std::replace(underscored.begin(), underscored.end(), '.', '_');
                    std::string lowered = underscored;
                    for (auto& ch : lowered) ch = (char)std::tolower((unsigned char)ch);
                    for (const std::string& key : {modName, underscored, lowered}) {
                        if (func) break;
                        auto mit = moduleFunctionIndex.find({key, memberName});
                        if (mit != moduleFunctionIndex.end()) {
                            const std::string& ln = mit->second->linkageName;
                            func = TheModule->getFunction(ln.empty() ? memberName : ln);
                        }
                    }
                    if (!func) func = resolveFunction(memberName);
                    if (!func)
                        fatalError("Unknown function '" + memberName + "'", member->line, member->col);
                    return generateGlobalCall(func, call);
                }
            }

            // Enum .str() / .name()
            if (member->memberName == "str" || member->memberName == "name") {
                if (auto* objLit = dynamic_cast<LiteralNode*>(member->object.get())) {
                    std::string enumType;
                    if (varEnumTypes.count(objLit->value))
                        enumType = varEnumTypes[objLit->value];
                    else if (enumVariants.count(objLit->value))
                        enumType = objLit->value; // e.g. Direction.str() — unlikely but handle it
                    if (!enumType.empty()) {
                        Function* strFn = TheModule->getFunction("__" + enumType + "_str");
                        if (strFn) {
                            Value* val = handleExpression(member->object.get());
                            if (val) return Builder.CreateCall(strFn, {val});
                        }
                    }
                }
            }

            // `Color.red()`: a struct name receiver names the type (a static
            // call) — not the constructor Callable it is as a value.
            Value* objPtr = nullptr;
            auto* recvLit = dynamic_cast<LiteralNode*>(member->object.get());
            if (!(recvLit && StructTypes.count(recvLit->value) && !varGen->exists(recvLit->value)))
                objPtr = handleExpression(member->object.get());
            std::string typeName;

            // Safe call: obj?.method(args) — skip the call if obj is null
            if (member->isSafeAccess && objPtr && objPtr->getType()->isPointerTy()) {
                Function* parentFunc = Builder.GetInsertBlock()->getParent();
                BasicBlock* preBB    = Builder.GetInsertBlock();
                BasicBlock* doCallBB = BasicBlock::Create(Context, "safe_call", parentFunc);
                BasicBlock* afterBB  = BasicBlock::Create(Context, "safe_after");
                Value* wasNull = Builder.CreateICmpEQ(objPtr, Constant::getNullValue(objPtr->getType()), "safe_isnull");
                Builder.CreateCondBr(wasNull, afterBB, doCallBB);

                // Execute the actual call in doCallBB
                Builder.SetInsertPoint(doCallBB);
                member->isSafeAccess = false;
                Value* res = handleCall(call);
                member->isSafeAccess = true;
                BasicBlock* callEndBB = Builder.GetInsertBlock();
                if (!callEndBB->getTerminator()) Builder.CreateBr(afterBB);

                // Merge results via PHI node — preserves actual return type
                parentFunc->getBasicBlockList().push_back(afterBB);
                Builder.SetInsertPoint(afterBB);
                if (res && !res->getType()->isVoidTy()) {
                    PHINode* phi = Builder.CreatePHI(res->getType(), 2, "safe_result");
                    phi->addIncoming(Constant::getNullValue(res->getType()), preBB);
                    phi->addIncoming(res, callEndBB);
                    if (!phi->getType()->isPointerTy()) safeNullFlags[phi] = wasNull;
                    return phi;
                }
                return nullptr;
            }

            // `obj.handler(args)` where `handler` is a Callable *field* (not
            // a method): call what the field holds. It used to fall through
            // the method lookup and silently do nothing.
            if (objPtr && objPtr->getType()->isPointerTy() &&
                objPtr->getType()->getPointerElementType()->isStructTy() && StructTypes.count("Callable")) {
                StructType* ost = cast<StructType>(objPtr->getType()->getPointerElementType());
                std::string oName = ost->getName().str();
                if (oName.rfind("struct.", 0) == 0) oName = oName.substr(7);
                bool isMethod = false;
                for (std::string c = oName; !c.empty() && !isMethod; ) {
                    isMethod = TheModule->getFunction(c + "_" + member->memberName) ||
                               resolveFunction(c + "_" + member->memberName);
                    c = (structHierarchy.count(c) && !structHierarchy[c].empty()) ? structHierarchy[c][0] : "";
                }
                Value* fieldPtr = isMethod ? nullptr : structGen->getMemberPtr(objPtr, member->memberName);
                Type* callablePtrTy = PointerType::getUnqual(StructTypes["Callable"]);
                if (fieldPtr) {
                    Type* ft = fieldPtr->getType()->getPointerElementType();
                    bool isCallableField = ft == callablePtrTy;
                    if (!isCallableField) {
                        auto& fields = structFieldTypes[oName];
                        auto fIt = fields.find(member->memberName);
                        isCallableField = fIt != fields.end() && fIt->second == "Callable";
                    }
                    if (isCallableField) {
                        Value* fnVal = Builder.CreateLoad(ft, fieldPtr, member->memberName);
                        Type* i8p = Type::getInt8PtrTy(Context);
                        FunctionCallee expect = TheModule->getOrInsertFunction("quirk_expect_callable", i8p, i8p);
                        Value* fnPtr = Builder.CreateCall(expect, {Builder.CreateBitCast(fnVal, i8p)});
                        fnPtr = Builder.CreateBitCast(fnPtr, callablePtrTy);
                        std::vector<Value*> argVals;
                        for (auto& a : call->args) argVals.push_back(handleExpression(a.value.get()));
                        return emitCallableCall(fnPtr, argVals);
                    }
                }
            }

            if (!objPtr) {
                if (auto lit = dynamic_cast<LiteralNode*>(member->object.get())) {
                    if (StructTypes.count(lit->value)) typeName = lit->value;
                }
                if (typeName.empty()) return nullptr;
            } else { 
                if (objPtr->getType()->isStructTy()) {
                    Value* mem = Builder.CreateAlloca(objPtr->getType());
                    Builder.CreateStore(objPtr, mem);
                    objPtr = mem;
                }
                if (objPtr->getType()->isPointerTy() && objPtr->getType()->getPointerElementType()->isPointerTy()) {
                    objPtr = Builder.CreateLoad(objPtr->getType()->getPointerElementType(), objPtr);
                }
                // Declared with an interface type: dispatch on the object's
                // runtime type instead of treating the pointer as a String.
                if (objPtr->getType()->isPointerTy() && objPtr->getType()->getPointerElementType()->isIntegerTy(8))
                    if (auto* recv = dynamic_cast<LiteralNode*>(member->object.get()))
                        if (auto vi = varInterfaceTypes.find(recv->value); vi != varInterfaceTypes.end()) {
                            BasicBlock* startBB = Builder.GetInsertBlock();
                            Value* r = emitInterfaceDispatch(vi->second, member->memberName, objPtr, call);
                            if (r || Builder.GetInsertBlock() != startBB) return r;
                        }
                // An untyped value with a method String doesn't have: it's
                // some struct — dispatch on its runtime type.
                if (objPtr->getType()->isPointerTy() && objPtr->getType()->getPointerElementType()->isIntegerTy(8) &&
                    !TheModule->getFunction("Core_String_String_" + member->memberName) &&
                    !resolveFunction("String_" + member->memberName) &&
                    !resolveFunction("String___" + member->memberName.substr(member->memberName.rfind("__", 0) == 0 ? 2 : 0))) {
                    BasicBlock* startBB = Builder.GetInsertBlock();
                    Value* r = emitDynamicDispatch(member->memberName, objPtr, call);
                    if (r || Builder.GetInsertBlock() != startBB) return r;
                    // No method, but a field by that name (`tree.can_drop(d, n)`
                    // with `tree: Any`, can_drop a Callable field): call what
                    // the field holds — a TypeError if it isn't a function.
                    if (Value* held = emitDynamicField(member->memberName, objPtr, "Any")) {
                        Type* i8p = Type::getInt8PtrTy(Context);
                        FunctionCallee expect = TheModule->getOrInsertFunction("quirk_expect_callable", i8p, i8p);
                        Value* fnPtr = Builder.CreateCall(expect, {Builder.CreateBitCast(held, i8p)});
                        fnPtr = Builder.CreateBitCast(fnPtr, PointerType::getUnqual(StructTypes["Callable"]));
                        std::vector<Value*> argVals;
                        for (auto& a : call->args) argVals.push_back(handleExpression(a.value.get()));
                        return emitCallableCall(fnPtr, argVals);
                    }
                    // Neither String nor any struct has it: no value could.
                    fatalError("no type has a method '" + member->memberName + "' with " +
                               std::to_string(call->args.size()) + " argument" + (call->args.size() == 1 ? "" : "s") +
                               " (the receiver's type isn't known here — annotate it to get a precise error)",
                               member->line, member->col);
                }
                // An untyped value and a method String has *and* some struct has
                // (`x.contains(...)`, `x.length()`): decide at runtime — the
                // struct's method for those structs, the String method
                // otherwise. It always took the String path, so a struct
                // receiver crashed.
                bool noSpread = true;
                for (auto& a : call->args) noSpread = noSpread && !a.isSpread;
                // Arguments evaluated ahead into temporaries (below); put back
                // when this call is done — every path after this reads them.
                std::vector<std::pair<size_t, std::unique_ptr<Node>>> savedArgs;
                struct RestoreArgs {
                    CallNode* c;
                    std::vector<std::pair<size_t, std::unique_ptr<Node>>>& saved;
                    ~RestoreArgs() { for (auto& [i, n] : saved) c->args[i].value = std::move(n); }
                } restoreArgs{call, savedArgs};
                if (objPtr->getType()->isPointerTy() && objPtr->getType()->getPointerElementType()->isIntegerTy(8) &&
                    !forcedStringCalls.count(call) && !member->isSafeAccess && noSpread) {
                    // Both paths below evaluate the arguments: an argument with
                    // effects or allocation (`b.join([1])`) is evaluated once
                    // here, into a temporary both paths read. (They used to
                    // skip the runtime check entirely, taking the String path.)
                    for (size_t ai = 0; ai < call->args.size(); ai++) {
                        if (isPureExpr(call->args[ai].value.get())) continue;
                        Value* v = handleExpression(call->args[ai].value.get());
                        if (!v) continue;
                        std::string tmp = "__qdyn_arg" + std::to_string(dynRecvCounter++);
                        varGen->defineLocalVariable(tmp, v);
                        savedArgs.push_back({ai, std::move(call->args[ai].value)});
                        call->args[ai].value = std::make_unique<LiteralNode>(tmp);
                    }
                    Function* curFn = Builder.GetInsertBlock()->getParent();
                    BasicBlock* strBB = BasicBlock::Create(Context, "dyn_str", curFn);
                    BasicBlock* startBB = Builder.GetInsertBlock();
                    std::vector<Type*> structRets;
                    Value* fromStruct = emitDynamicDispatch(member->memberName, objPtr, call, strBB, &structRets);
                    if (!fromStruct && Builder.GetInsertBlock() == startBB) {
                        strBB->eraseFromParent();           // no struct has it: plain String path below
                    } else {
                        BasicBlock* structEnd = Builder.GetInsertBlock();
                        BasicBlock* mergeBB = BasicBlock::Create(Context, "dyn_str_merge", curFn);
                        // String path, on the already-evaluated receiver.
                        Builder.SetInsertPoint(strBB);
                        std::string tmp = "__qdyn_recv" + std::to_string(dynRecvCounter++);
                        varGen->defineLocalVariable(tmp, objPtr);
                        std::unique_ptr<Node> saved = std::move(member->object);
                        member->object = std::make_unique<LiteralNode>(tmp);
                        forcedStringCalls.insert(call);
                        Value* fromString = handleCall(call);
                        forcedStringCalls.erase(call);
                        member->object = std::move(saved);
                        BasicBlock* strEnd = Builder.GetInsertBlock();
                        // Merge as the String method's result type (what Sema typed the call)
                        // — unless a struct's method returns something else (`Box.split`
                        // -> String vs String.split -> List): then both stay boxed (Any),
                        // or the struct's String was read as a List.
                        Type* rt = (fromString && !fromString->getType()->isVoidTy()) ? fromString->getType() : nullptr;
                        if (rt) {
                            bool same = true;
                            for (Type* t : structRets) same = same && t == rt;
                            if (!same) {
                                Type* i8p = Type::getInt8PtrTy(Context);
                                Builder.SetInsertPoint(strEnd);
                                fromString = boxToVoidPtr(fromString);
                                strEnd = Builder.GetInsertBlock();
                                rt = i8p;
                            }
                        }
                        Value* structVal = nullptr;
                        if (fromStruct) {
                            Builder.SetInsertPoint(structEnd);
                            if (rt) {
                                Type* i8p = Type::getInt8PtrTy(Context);
                                Value* boxed = fromStruct->getType() == i8p ? fromStruct : Builder.CreateBitCast(fromStruct, i8p);
                                if (rt == i8p) structVal = boxed;
                                else if (rt->isIntegerTy(1)) {
                                    FunctionCallee toBool = TheModule->getOrInsertFunction("quirk_any_as_bool",
                                        Type::getInt32Ty(Context), i8p);
                                    structVal = Builder.CreateICmpNE(Builder.CreateCall(toBool, {boxed}),
                                                                     ConstantInt::get(Type::getInt32Ty(Context), 0));
                                } else if (rt->isIntegerTy() || rt->isDoubleTy() ||
                                           (rt->isPointerTy() && rt->getPointerElementType()->isStructTy()))
                                    structVal = emitUnboxToType(boxed, rt);
                                else
                                    structVal = Builder.CreateBitCast(boxed, rt);
                            }
                            structEnd = Builder.GetInsertBlock();
                            Builder.CreateBr(mergeBB);
                        }
                        Builder.SetInsertPoint(strEnd);
                        if (!strEnd->getTerminator()) Builder.CreateBr(mergeBB);
                        Builder.SetInsertPoint(mergeBB);
                        if (!rt) return nullptr;
                        PHINode* phi = Builder.CreatePHI(rt, 2, "dyn_str_r");
                        if (fromStruct) phi->addIncoming(structVal, structEnd);
                        phi->addIncoming(fromString, strEnd);
                        return phi;
                    }
                }
                // `x.length()` with `x` untyped and no struct's length() for it
                // (those dispatched above): by its runtime type — a List's items,
                // a Map's entries, a String's characters (null: 0). It was String's
                // on x's text: "[1, 2, 3]".length() is 9.
                if (member->memberName == "length" && call->args.empty() && objPtr->getType()->isPointerTy() &&
                    objPtr->getType()->getPointerElementType()->isIntegerTy(8)) {
                    Type* i8p = Type::getInt8PtrTy(Context);
                    FunctionCallee lenFn = TheModule->getOrInsertFunction("quirk_opaque_length", Type::getInt64Ty(Context), i8p);
                    return Builder.CreateCall(lenFn, {objPtr}, "opaque_len");
                }
                if (objPtr->getType()->isPointerTy() && objPtr->getType()->getPointerElementType()->isIntegerTy(8)) {
                    // i8* is a boxed list element (String* or tagged int cast to void*); unbox via
                    // quirk_opaque_to_string_or_null so a null receiver (Map.get miss) stays null —
                    // String methods are null-safe, so `v.length()` is 0, not len("null").
                    Function* opaqueToStr = TheModule->getFunction("quirk_opaque_to_string_or_null");
                    if (!opaqueToStr) {
                        Type* retTy = StructTypes.count("String")
                            ? (Type*)PointerType::getUnqual(StructTypes["String"])
                            : (Type*)Type::getInt8PtrTy(Context);
                        FunctionType* ft = FunctionType::get(retTy, {Type::getInt8PtrTy(Context)}, false);
                        opaqueToStr = Function::Create(ft, Function::ExternalLinkage, "quirk_opaque_to_string_or_null", TheModule.get());
                    }
                    objPtr = Builder.CreateCall(opaqueToStr, {objPtr}, "deboxed_str");
                }

                if (objPtr->getType()->isIntegerTy(1)) typeName = "Bool";
                else if (objPtr->getType()->isIntegerTy()) typeName = "Int";
                else if (objPtr->getType()->isDoubleTy()) typeName = "Double";
                else if (objPtr->getType()->isPointerTy() && objPtr->getType()->getPointerElementType()->isStructTy()) {
                    StructType* st = cast<StructType>(objPtr->getType()->getPointerElementType());
                    typeName = st->getName().str();
                    if (typeName.find("struct.") == 0) typeName = typeName.substr(7);

                    // Any* — unbox to String for method dispatch (most common case)
                    // For full dynamic dispatch, a switch on tag would be needed.
                    if (typeName == "Any") {
                        Function* anyStr = TheModule->getFunction("Core_Primitives_Any_to_str");
                        if (anyStr) {
                            objPtr = Builder.CreateCall(anyStr, {objPtr});
                            typeName = "String";
                        }
                    }
                } else if (objPtr->getType()->isPointerTy() && objPtr->getType()->getPointerElementType()->isPointerTy()) {
                    // Double pointer — load once more and retry
                    objPtr = Builder.CreateLoad(objPtr->getType()->getPointerElementType(), objPtr);
                    if (objPtr->getType()->isPointerTy() && objPtr->getType()->getPointerElementType()->isStructTy()) {
                        StructType* st = cast<StructType>(objPtr->getType()->getPointerElementType());
                        typeName = st->getName().str();
                        if (typeName.find("struct.") == 0) typeName = typeName.substr(7);
                    } else {
                        if (verbose) std::cerr << "[Codegen] WARNING: cannot resolve type for method call '." << member->memberName << "' after double-pointer load\n";
                        return nullptr;
                    }
                } else {
                    if (verbose) {
                        std::string typStr;
                        llvm::raw_string_ostream rso(typStr);
                        objPtr->getType()->print(rso);
                        std::cerr << "[Codegen] WARNING: unhandled object type '" << rso.str() << "' for method call '." << member->memberName << "' — returning nullptr\n";
                    }
                    return nullptr;
                }
            }

            if (objPtr) {
                Value* extResult = typeExtensions->tryHandleMethod(typeName, member->memberName, objPtr, call->args, [this](Node* n) { return this->handleExpression(n); });
                if (extResult) return extResult;
            }

            // --- Lambda-aware List functional methods ---
            // These are handled via normal function resolution (the methods are declared
            // as extern in list.quirk so resolveFunction returns the correct linkage name).
            // We only intercept here to evaluate the Callable* argument correctly.
            static const std::set<std::string> listFunctionalMethods = {
                "map", "filter", "each", "reduce", "any", "all", "find"
            };
            if (objPtr && listFunctionalMethods.count(member->memberName) &&
                typeName.find("List") != std::string::npos && !call->args.empty()) {
                StructType* callTy = StructTypes["Callable"];
                Type* callPtrTy = PointerType::getUnqual(callTy);

                // Find the function via the normal resolution path (handles linkage names)
                Function* fn = resolveFunction(typeName + "_" + member->memberName);
                if (!fn) fn = TheModule->getFunction(typeName + "_" + member->memberName);

                if (member->memberName == "reduce" && call->args.size() >= 2) {
                    Value* initial  = handleExpression(call->args[0].value.get());
                    Value* callable = handleExpression(call->args[1].value.get());
                    if (callable && callable->getType() != callPtrTy)
                        callable = Builder.CreateBitCast(callable, callPtrTy);
                    if (fn) return Builder.CreateCall(fn, {objPtr, boxToVoidPtr(initial), callable});
                } else {
                    Value* callable = handleExpression(call->args[0].value.get());
                    if (callable && callable->getType() != callPtrTy)
                        callable = Builder.CreateBitCast(callable, callPtrTy);
                    if (fn) {
                        Value* result = Builder.CreateCall(fn, {objPtr, callable});
                        // any/all are `-> Bool` but the C side returns an `int`
                        // (declared i32): narrow to i1, or they print as 1 / 0.
                        if ((member->memberName == "any" || member->memberName == "all")
                            && result->getType()->isIntegerTy() && !result->getType()->isIntegerTy(1))
                            result = Builder.CreateICmpNE(result, ConstantInt::get(result->getType(), 0));
                        return result;
                    }
                }
            }
            // --- end lambda List methods ---

            std::string funcName = typeName + "_" + member->memberName;
            Function* func = TheModule->getFunction(funcName);

            // Fallback: try triple-underscore operator convention
            // (e.g. List___get, Map___get). This form arises when the
            // method's source name was a dunder like `__get` and the
            // parser mangled it to `<Type>___get` (struct + `_` +
            // `__get` = 3 underscores). Restrict the fallback to
            // member names that *already* start with `_` — without
            // the gate, `.add(...)` happily matches `Set___add` (a
            // user-defined `__add` magic method), and the call's
            // (self, Int) args get jammed into the magic method's
            // (self, Set) signature — Int-as-Set crashes at runtime.
            if (!func && !member->memberName.empty() && member->memberName[0] == '_') {
                func = TheModule->getFunction(typeName + "___" + member->memberName);
            }

            // Constructor fallback: super().__init(v)
            // Parser stores __init under "TypeName__init" (no separator), while
            // the general method-dispatch path produces "TypeName___init" (with _).
            // resolveFunction consults functionDeclarations + linkageName so it
            // correctly reaches extern implementations like Core_String_String___init.
            if (!func && member->memberName == "__init") {
                func = resolveFunction(typeName + "__init");   // user-defined parent path
                if (!func) func = resolveFunction(typeName + "___init"); // extern parent fallback
            }

            // Walk inheritance chain for inherited methods (user-defined parents only;
            // extern parents are resolved via resolveFunction below).
            if (!func && structHierarchy.count(typeName)) {
                auto searchHierarchy = [&](const std::string& currentType, auto& self) -> Function* {
                    auto hit = structHierarchy.find(currentType);
                    if (hit == structHierarchy.end()) return nullptr;
                    for (const std::string& parentName : hit->second) {
                        Function* foundFunc = TheModule->getFunction(parentName + "_" + member->memberName);
                        if (!foundFunc) foundFunc = TheModule->getFunction(parentName + "___" + member->memberName);
                        if (!foundFunc) foundFunc = resolveFunction(parentName + "_"   + member->memberName);
                        if (!foundFunc) foundFunc = resolveFunction(parentName + "___" + member->memberName);
                        if (!foundFunc && member->memberName == "__init") {
                            foundFunc = resolveFunction(parentName + "__init");
                            if (!foundFunc) foundFunc = resolveFunction(parentName + "___init");
                        }
                        if (foundFunc) return foundFunc;
                        foundFunc = self(parentName, self);
                        if (foundFunc) return foundFunc;
                    }
                    return nullptr;
                };
                func = searchHierarchy(typeName, searchHierarchy);
            }

            // --- LINKAGE NAME FALLBACK ---
            // Extern struct methods may be registered under a full linkage name
            // (e.g. "Core_String_String_contains") — try resolveFunction for both
            // the plain and triple-underscore key forms.
            if (!func) func = resolveFunction(typeName + "_"   + member->memberName);
            if (!func) func = resolveFunction(typeName + "___" + member->memberName);

                        // --- METHOD ALIAS TABLE ---
            // Maps Quirk method names to their actual LLVM function names.
            // Needed when the Quirk name differs from the compiled name
            // (e.g. Exception.traceback() -> Exception_print_traceback).
            if (!func) {
                static const std::map<std::string, std::map<std::string, std::string>> methodAliases = {
                    {"Exception", {
                        {"traceback", "Exception_print_traceback"},
                    }},
                };
                auto typeIt = methodAliases.find(typeName);
                if (typeIt != methodAliases.end()) {
                    auto aliasIt = typeIt->second.find(member->memberName);
                    if (aliasIt != typeIt->second.end()) {
                        func = TheModule->getFunction(aliasIt->second);
                    }
                }
                // Also search parent types for the alias
                if (!func && structHierarchy.count(typeName)) {
                    for (const auto& parent : structHierarchy[typeName]) {
                        auto parentIt = methodAliases.find(parent);
                        if (parentIt != methodAliases.end()) {
                            auto aliasIt = parentIt->second.find(member->memberName);
                            if (aliasIt != parentIt->second.end()) {
                                func = TheModule->getFunction(aliasIt->second);
                                if (func) break;
                            }
                        }
                    }
                }
            }
            // --------------------------

            if (!func) {
                // Fallback: if the name is an actual struct field (e.g. str.length()),
                // return the field value directly. This handles field-as-method calls.
                // Only do this when objPtr is known and the field exists in structLayouts.
                if (objPtr) {
                    Value* fieldVal = structGen->generateMemberAccess(objPtr, member->memberName);
                    if (fieldVal) return fieldVal;
                }
                fatalError("Unknown method '" + typeName + "." + member->memberName + "'",
                           member->line, member->col);
            }

            guardReceiver(member->object.get(), objPtr, "call", member->memberName + "()");

            // --- VIRTUAL DISPATCH ---
            // When a method is overridden in a subclass and the receiver is a vtable-eligible
            // struct, generate a switch on __type_id (field 0) instead of a direct call.
            // super() calls are always static — skip dispatch for those.
            {
                bool isSuperCall = false;
                if (auto callExpr = dynamic_cast<CallNode*>(member->object.get()))
                    if (auto lit2 = dynamic_cast<LiteralNode*>(callExpr->callee.get()))
                        isSuperCall = (lit2->value == "super");

                const std::vector<std::pair<std::string,int>>* overridesPtr = nullptr;
                std::string dispatchSuffix;   // set when keyed on the resolved name
                if (!isSuperCall && objPtr && structGen->isVtableEligible(typeName)) {
                    // Same key the override map was built with (Post-Pass-3
                    // methodSuffix): `_hook` mangles to `Cls__hook`, whose
                    // suffix reads as `__hook`, so look it up that way —
                    // otherwise `_`-prefixed methods were never overridden.
                    // Methods mangle as `Cls_<name>` (only __init is `Cls__init`),
                    // and the map's key is what follows `Cls`, minus one `_`
                    // unless that leaves a leading `__`: `hook` -> "hook",
                    // `_hook` -> "__hook", `__str` -> "___str".
                    const std::string& mn = member->memberName;
                    std::string key = (!mn.empty() && mn[0] == '_') ? "_" + mn : mn;
                    // When the call resolved to the type's own function under
                    // another name (`b.str()` -> `Base___str`), key on that.
                    if (func) {
                        std::string fname = func->getName().str();
                        if (fname.size() > typeName.size() && fname.compare(0, typeName.size(), typeName) == 0) {
                            std::string sfx = fname.substr(typeName.size());
                            std::string k2 = (sfx.size() >= 2 && sfx[0] == '_' && sfx[1] == '_') ? sfx
                                           : (!sfx.empty() && sfx[0] == '_') ? sfx.substr(1) : "";
                            if (!k2.empty() && structGen->getOverrides(typeName, k2)) {
                                key = k2;
                                dispatchSuffix = sfx;
                            }
                        }
                    }
                    overridesPtr = structGen->getOverrides(typeName, key);
                }
                if (overridesPtr) {
                    const auto& overrides = *overridesPtr;

                    // Pre-evaluate non-self arguments once before the switch.
                    std::vector<Value*> rawArgs;
                    for (const auto& cArg : call->args)
                        rawArgs.push_back(handleExpression(cArg.value.get()));

                    // Load __type_id from field 0 of the receiver.
                    StructType* recvST = cast<StructType>(objPtr->getType()->getPointerElementType());
                    Value* tidPtr = Builder.CreateStructGEP(recvST, objPtr, 0, "tid_ptr");
                    Value* tid    = Builder.CreateLoad(Type::getInt32Ty(Context), tidPtr, "tid");

                    Function* curFn   = Builder.GetInsertBlock()->getParent();
                    Type*     retTy   = func->getReturnType();
                    bool      isVoid  = retTy->isVoidTy();

                    BasicBlock* defaultBB = BasicBlock::Create(Context, "vd_def", curFn);
                    BasicBlock* mergeBB   = BasicBlock::Create(Context, "vd_merge", curFn);
                    SwitchInst* sw = Builder.CreateSwitch(tid, defaultBB, (unsigned)overrides.size());

                    std::vector<std::pair<BasicBlock*, Value*>> phiInputs;

                    // Helper to coerce a pre-computed arg to the expected LLVM type.
                    auto coerce = [&](Value* v, Type* expected) -> Value* {
                        if (v->getType() == expected) return v;
                        if (v->getType()->isPointerTy() && expected->isPointerTy())
                            return Builder.CreateBitCast(v, expected);
                        if (v->getType()->isIntegerTy() && expected->isIntegerTy())
                            return Builder.CreateIntCast(v, expected, true);
                        if (v->getType()->isIntegerTy() && expected->isDoubleTy())
                            return Builder.CreateSIToFP(v, expected);
                        return v;
                    };

                    // Every struct below `typeName` gets a case: its own method,
                    // or the nearest one it inherits (a `Toolbar : Row` uses
                    // Row's `children`). Only the structs that define the
                    // method used to — a grandchild that didn't fell back to
                    // the base's version.
                    const std::string& mn = member->memberName;
                    auto ownFn = [&](const std::string& cls) -> Function* {
                        std::string fn = dispatchSuffix.empty() ? cls + "_" + mn : cls + dispatchSuffix;
                        Function* f = TheModule->getFunction(fn);
                        if (!f) f = resolveFunction(fn);
                        if (!f && mn.size() >= 2 && mn[0] == '_' && mn[1] == '_') {
                            f = TheModule->getFunction(cls + mn);            // `Cls__init` form
                            if (!f) f = resolveFunction(cls + mn);
                        }
                        return f;
                    };
                    std::function<Function*(const std::string&)> nearestFn = [&](const std::string& cls) -> Function* {
                        if (cls == typeName) return nullptr;
                        if (Function* f = ownFn(cls)) return f;
                        if (structHierarchy.count(cls))
                            for (const auto& par : structHierarchy[cls])
                                if (structGen->inheritsFrom(par, typeName))
                                    if (Function* f = nearestFn(par)) return f;
                        return nullptr;
                    };
                    std::vector<std::tuple<std::string, int, Function*>> cases;
                    for (const auto& [cname, cid] : structGen->typeIds()) {
                        if (cname == typeName || !structGen->inheritsFrom(cname, typeName)) continue;
                        if (Function* f = nearestFn(cname)) if (f != func) cases.push_back({cname, cid, f});
                    }
                    (void)overrides;
                    for (const auto& [subName, subId, subFn] : cases) {

                        BasicBlock* caseBB = BasicBlock::Create(Context, "vd_" + subName, curFn);
                        sw->addCase(ConstantInt::get(Type::getInt32Ty(Context), subId), caseBB);
                        Builder.SetInsertPoint(caseBB);

                        Value* castSelf = objPtr;
                        // `self` as the method's class (an inherited method's
                        // is the ancestor that defines it).
                        Type* selfTy = subFn->arg_size() > 0 ? subFn->getFunctionType()->getParamType(0) : nullptr;
                        if (selfTy && selfTy->isPointerTy() && castSelf->getType() != selfTy)
                            castSelf = Builder.CreateBitCast(castSelf, selfTy, "as_" + subName);
                        std::vector<Value*> subArgs = {castSelf};
                        for (size_t i = 0; i < rawArgs.size(); i++) {
                            size_t pi = i + 1;
                            subArgs.push_back(pi < subFn->arg_size()
                                ? coerce(rawArgs[i], subFn->getFunctionType()->getParamType(pi))
                                : rawArgs[i]);
                        }
                        Value* subResult = Builder.CreateCall(subFn, subArgs, isVoid ? "" : "vd_r");
                        Builder.CreateBr(mergeBB);
                        if (!isVoid) phiInputs.push_back({caseBB, subResult});
                    }

                    // Default: static dispatch to the statically resolved method.
                    Builder.SetInsertPoint(defaultBB);
                    Value* defSelf = objPtr;
                    if (func->arg_size() > 0) {
                        Type* expSelf = func->getFunctionType()->getParamType(0);
                        if (defSelf->getType() != expSelf &&
                            defSelf->getType()->isPointerTy() && expSelf->isPointerTy())
                            defSelf = Builder.CreateBitCast(defSelf, expSelf, "as_parent");
                    }
                    std::vector<Value*> defArgs = {defSelf};
                    for (size_t i = 0; i < rawArgs.size(); i++) {
                        size_t pi = i + 1;
                        defArgs.push_back(pi < func->arg_size()
                            ? coerce(rawArgs[i], func->getFunctionType()->getParamType(pi))
                            : rawArgs[i]);
                    }
                    Value* defResult = Builder.CreateCall(func, defArgs, isVoid ? "" : "vd_def_r");
                    Builder.CreateBr(mergeBB);

                    Builder.SetInsertPoint(mergeBB);
                    if (!isVoid) {
                        PHINode* phi = Builder.CreatePHI(retTy, (unsigned)(phiInputs.size() + 1), "vd_phi");
                        for (auto& [bb, v] : phiInputs) phi->addIncoming(v, bb);
                        phi->addIncoming(defResult, defaultBB);
                        if (phi->getType()->isIntegerTy(32) &&
                            externBoolReturnFunctions.count(func->getName().str()))
                            return Builder.CreateTrunc(phi, Type::getInt1Ty(Context));
                        return phi;
                    }
                    return nullptr;
                }
            }
            // --- END VIRTUAL DISPATCH ---

            std::vector<Value*> args;
            if (objPtr) {
                // --- FIX: Safely cast 'self' to the parent class type if calling an inherited method ---
                if (func->arg_size() > 0) {
                    Type* expectedSelfType = func->getFunctionType()->getParamType(0);
                    if (objPtr->getType() != expectedSelfType) {
                        if (objPtr->getType()->isPointerTy() && expectedSelfType->isPointerTy()) {
                            objPtr = Builder.CreateBitCast(objPtr, expectedSelfType);
                        } else if (objPtr->getType()->isIntegerTy(1) && expectedSelfType->isIntegerTy(32)) {
                            // Bool self widening: C ABI passes Bool as int (i32)
                            objPtr = Builder.CreateZExt(objPtr, expectedSelfType);
                        } else if (objPtr->getType()->isIntegerTy() && expectedSelfType->isIntegerTy()) {
                            objPtr = Builder.CreateIntCast(objPtr, expectedSelfType, /*isSigned=*/true);
                        }
                    }
                }
                args.push_back(objPtr);
            }

            processCallArgs(func, call->args, args, (objPtr ? 1 : 0));
            Value* result = Builder.CreateCall(func, args);
            // Extern Bool-returning methods are widened to i32 for C ABI — truncate back to i1.
            if (result->getType()->isIntegerTy(32) &&
                externBoolReturnFunctions.count(func->getName().str()))
                return Builder.CreateTrunc(result, Type::getInt1Ty(Context));
            return result;
        }

        // Fallback: callee is an arbitrary expression that hopefully evaluates
        // to a Callable. Handles the `<expr>(args)` case where <expr> is itself
        // a call (e.g. `wrap(double)(5)`), a member access yielding a Callable,
        // or anything else producing a Callable* at runtime.
        if (Value* calleeVal = handleExpression(call->callee.get())) {
            Type* i8PtrTy = Type::getInt8PtrTy(Context);
            // A Callable returned from another Callable call comes back boxed
            // as `i8*` (the Callable ABI returns i8*). Bitcast to Callable*
            // so we can dispatch. Without this, `make_adder()(id_fn)(5)` —
            // where the middle call returns a Callable — silently no-ops.
            if (calleeVal->getType() == i8PtrTy && StructTypes.count("Callable")) {
                calleeVal = Builder.CreateBitCast(
                    calleeVal,
                    PointerType::getUnqual(StructTypes["Callable"]),
                    "boxed_callable");
            }
            if (calleeVal->getType()->isPointerTy()
             && calleeVal->getType()->getPointerElementType()->isStructTy()) {
                StructType* st = cast<StructType>(calleeVal->getType()->getPointerElementType());
                if (st == StructTypes["Callable"]) {
                    std::vector<Value*> argVals;
                    for (auto& a : call->args) argVals.push_back(handleExpression(a.value.get()));
                    return emitCallableCall(calleeVal, argVals);
                }
            }
        }
        return nullptr;
    }
    
    Value* generateGlobalCall(Function* func, CallNode* call) {
        std::vector<Value*> finalArgs;
        processCallArgs(func, call->args, finalArgs, 0);
        Value* result = Builder.CreateCall(func, finalArgs);
        // Extern Bool-returning functions are widened to i32 for C ABI.
        // Truncate back to i1 so the rest of codegen (print, comparisons, etc.) sees Bool.
        if (result->getType()->isIntegerTy(32) &&
            externBoolReturnFunctions.count(func->getName().str()))
            return Builder.CreateTrunc(result, Type::getInt1Ty(Context));
        return result;
    }

    // Resolves a Quirk function name to an LLVM Function*, consulting
    // functionDeclarations for the stored linkageName before falling back
    // to a direct module lookup.
    Function* resolveFunction(const std::string& name,
                              const std::string& classPrefix = "") {
        if (functionDeclarations.count(name)) {
            const std::string& ln = functionDeclarations[name]->linkageName;
            Function* f = TheModule->getFunction(ln.empty() ? name : ln);
            if (f) return f;
        }
        Function* f = TheModule->getFunction(name);
        if (f) return f;
        if (!classPrefix.empty())
            f = TheModule->getFunction(classPrefix + "_" + name);
        return f;
    }

    void processCallArgs(Function* func, const std::vector<Arg>& astArgs, std::vector<Value*>& finalArgs, size_t offset) {
        std::string funcName = func->getName().str();
        FunctionNode* funcNode = functionDeclarations[funcName];

        bool isVariadic = variadicFunctions.count(funcName);
        size_t fixedArgCount = func->arg_size();

        // Find which LLVM param index is the variadic List slot.
        // Use fixedArgCount as a sentinel meaning "no variadic slot" for non-variadic functions.
        size_t variadicSlot = fixedArgCount;  // sentinel: out-of-range
        if (isVariadic) {
            // Default: last param (backward-compat for functions where *args is last).
            variadicSlot = fixedArgCount > 0 ? fixedArgCount - 1 : 0;
            if (funcNode) {
                size_t astOffset = offset;
                for (size_t pi = 0; pi < funcNode->parameters.size(); pi++) {
                    if (funcNode->parameters[pi].isVariadic) {
                        variadicSlot = pi + astOffset;
                        break;
                    }
                }
            }
        }
        size_t requiredFixedCount = isVariadic ? (fixedArgCount - 1) : fixedArgCount;

        std::vector<Value*> matchedArgs(fixedArgCount, nullptr);
        std::vector<Value*> variadicBundle;

        size_t positionalIdx = offset;
        bool hasSeenNamedArg = false;

        // Check for a single spread arg `...list` targeting a variadic function
        // In this case pass the list directly as the variadic List parameter.
        bool usedSpreadDirect = false;
        if (isVariadic && astArgs.size() == 1 && astArgs[0].isSpread) {
            Value* spreadList = handleExpression(astArgs[0].value.get());
            if (spreadList) {
                // Fill any fixed args before the variadic slot with nullptr (no positional args)
                for (size_t i = offset; i < requiredFixedCount; i++)
                    finalArgs.push_back(Constant::getNullValue(func->getFunctionType()->getParamType(i)));
                finalArgs.push_back(spreadList);
                usedSpreadDirect = true;
            }
        }
        if (usedSpreadDirect) return;

        // `f(a, ...xs)`: the spread lists, to splice element by element into
        // the variadic List (pushing the List itself made it one element).
        std::set<size_t> spreadAt;   // indexes into variadicBundle
        for (const auto& arg : astArgs) {
            if (arg.isSpread) {
                spreadAt.insert(variadicBundle.size());
                variadicBundle.push_back(handleExpression(arg.value.get()));
                continue;
            }
            if (!arg.name.empty()) {
                hasSeenNamedArg = true;
                bool found = false;
                if (funcNode) {
                    for (size_t i = offset; i < fixedArgCount; ++i) {
                        if (i == variadicSlot) continue;  // skip the variadic List slot
                        size_t paramIdx = i - offset;
                        if (paramIdx < funcNode->parameters.size() && funcNode->parameters[paramIdx].name == arg.name) {
                            if (matchedArgs[i] != nullptr) return;
                            matchedArgs[i] = handleExpression(arg.value.get());
                            found = true;
                            break;
                        }
                    }
                }
                if (!found) return;
            } else {
                // Positional args fill fixed slots that appear BEFORE variadicSlot in the
                // parameter list; everything else (including overflow) goes to the bundle.
                // This mirrors Python semantics: def f(*args, sep=" ") — all positional → *args.
                if (isVariadic && hasSeenNamedArg) {
                    variadicBundle.push_back(handleExpression(arg.value.get()));
                } else {
                    while (positionalIdx < variadicSlot && matchedArgs[positionalIdx] != nullptr)
                        positionalIdx++;
                    if (positionalIdx < variadicSlot) {
                        matchedArgs[positionalIdx] = handleExpression(arg.value.get());
                        positionalIdx++;
                    } else {
                        variadicBundle.push_back(handleExpression(arg.value.get()));
                    }
                }
            }
        }

        // Build the variadic List now so we can place it at the correct slot position.
        Value* variadicList = nullptr;
        if (isVariadic) {
            std::vector<Value*> castedVariadic;
            std::vector<Value*> spreads;            // in bundle order, after the singles
            std::vector<size_t> spreadPos;          // how many singles precede each
            for (size_t bi = 0; bi < variadicBundle.size(); bi++) {
                Value* vArg = variadicBundle[bi];
                if (spreadAt.count(bi)) {
                    spreads.push_back(vArg);
                    spreadPos.push_back(castedVariadic.size());
                    continue;
                }
                Type* ty = vArg->getType();
                if (ty->isPointerTy() && ty->getPointerElementType()->isStructTy()) {
                    StructType* st = cast<StructType>(ty->getPointerElementType());
                    if (st->getName().str().find("String") == std::string::npos &&
                        st != StructTypes["Callable"]) {          // (a function passed to *args stays one)
                        std::string sName = st->getName().str();
                        if (sName.find("struct.") == 0) sName = sName.substr(7);
                        Function* strFunc = structGen->virtualStr(sName, TheModule->getFunction(sName + "___str"));
                        if (strFunc) {
                            vArg = Builder.CreateCall(strFunc, {vArg});
                            if (vArg->getType()->isPointerTy() &&
                                vArg->getType()->getPointerElementType()->isIntegerTy(8)) {
                                std::vector<Value*> boxArgs = {vArg};
                                vArg = structGen->allocateAndInit("String", boxArgs);
                            }
                        }
                    }
                }
                // Delegate to the canonical boxer — it knows how to handle
                // i1, integers (IntToPtr), doubles (bitcast→i64→inttoptr),
                // and pointers. Previous hand-rolled chain crashed LLVM
                // with `Invalid bitcast: i8* bitcast (double ... to i8*)`
                // because doubles aren't pointer-sized and bitcast can't
                // bridge across non-pointer types.
                vArg = boxToVoidPtr(vArg);
                castedVariadic.push_back(vArg);
            }
            if (spreads.empty()) {
                variadicList = structGen->createListFromValues(castedVariadic);
            } else {
                // Rebuild in argument order: runs of singles, then each spread
                // list's elements (List.append_all).
                std::vector<Value*> none;
                variadicList = structGen->createListFromValues(none);
                Type* listPtr = variadicList->getType();
                FunctionCallee appendFn = TheModule->getOrInsertFunction("Core_Collections_List_List_append",
                    Type::getVoidTy(Context), listPtr, Type::getInt8PtrTy(Context));
                FunctionCallee extendFn = TheModule->getOrInsertFunction("Core_Collections_List_List_append_all",
                    Type::getVoidTy(Context), listPtr, listPtr);
                size_t next = 0;
                for (size_t k = 0; k <= spreads.size(); k++) {
                    size_t upto = k < spreads.size() ? spreadPos[k] : castedVariadic.size();
                    for (; next < upto; next++)
                        Builder.CreateCall(appendFn, {variadicList, Builder.CreateBitCast(castedVariadic[next], Type::getInt8PtrTy(Context))});
                    if (k < spreads.size()) {
                        Value* sp = spreads[k];
                        if (sp->getType() != listPtr) sp = Builder.CreateBitCast(sp, listPtr);
                        Builder.CreateCall(extendFn, {variadicList, sp});
                    }
                }
            }
        }

        // Emit each LLVM param slot in order (offset..fixedArgCount).
        // The variadic slot gets the pre-built List; other slots get matched/default values.
        for (size_t i = offset; i < fixedArgCount; i++) {
            if (isVariadic && i == variadicSlot) {
                finalArgs.push_back(variadicList);
                continue;
            }

            size_t astIdx = i - offset;
            Value* argVal = matchedArgs[i];

            if (!argVal && funcNode && astIdx < funcNode->parameters.size() && funcNode->parameters[astIdx].defaultValue) {
                argVal = handleExpression(funcNode->parameters[astIdx].defaultValue.get());
            }

            if (!argVal) return;  // required arg missing

            Type* expectedType = func->getFunctionType()->getParamType(i);

            // Auto-box to Any* when function expects it
            if (expectedType->isPointerTy() && expectedType->getPointerElementType()->isStructTy()) {
                std::string pName = cast<StructType>(expectedType->getPointerElementType())->getName().str();
                if (pName == "Any" || pName == "struct.Any") {
                    argVal = emitBox(argVal);
                    if (argVal->getType() != expectedType)
                        argVal = Builder.CreateBitCast(argVal, expectedType);
                    finalArgs.push_back(argVal);
                    continue;
                }
            }
            // Tuple boxing for `Any`-typed extern params whose LLVM
            // signature uses `i8*` (v3.25.0). Without this, a Tuple
            // passed to `xs.append((1, "a"))` stores the raw Tuple*
            // and `quirk_opaque_to_string` can't classify it for
            // display.
            //
            // Pairs with `quirk_opaque_to_struct` (emitted by
            // `emitUnboxToType`) so the symmetric assignment
            // `p: Tuple = xs.get(0)` extracts `Any->ptr` back to a
            // genuine Tuple* — keeps itertools' raw-tuple storage
            // shape working alongside the new boxed-tuple shape.
            if (funcNode && astIdx < funcNode->parameters.size() &&
                funcNode->parameters[astIdx].type == "Any" &&
                expectedType == Type::getInt8PtrTy(Context) &&
                argVal->getType()->isPointerTy() &&
                argVal->getType()->getPointerElementType()->isStructTy()) {
                StructType* st = cast<StructType>(argVal->getType()->getPointerElementType());
                std::string sName = st->getName().str();
                if (sName.find("struct.") == 0) sName = sName.substr(7);
                if (sName == "Tuple" || sName.rfind("Tuple.", 0) == 0) {
                    Value* asPtr = Builder.CreateBitCast(argVal, Type::getInt8PtrTy(Context));
                    Function* boxFn = TheModule->getFunction("Core_Primitives_Any_box_tuple");
                    if (boxFn) {
                        Value* boxed = Builder.CreateCall(boxFn, {asPtr});
                        finalArgs.push_back(boxed);
                        continue;
                    }
                }
            }

            if (argVal->getType()->isIntegerTy(1) && expectedType->isIntegerTy(32)) {
                argVal = Builder.CreateZExt(argVal, Type::getInt32Ty(Context));
            }

            // `super().__init(text)` in a String subclass: the runtime
            // `__init(String*, char* raw)` reads `raw` as C chars, but the
            // Quirk-side `raw: Any` would bitcast the String* itself — the
            // new string's contents became the pointer's bytes. Pass the
            // buffer instead (via quirk_string_display, so a null String
            // copies as "null" — same as print and `+` — instead of crashing).
            if (funcName == "Core_String_String___init" && i == 1 &&
                expectedType == Type::getInt8PtrTy(Context) &&
                argVal->getType()->isPointerTy() &&
                argVal->getType()->getPointerElementType()->isStructTy()) {
                std::string sName = cast<StructType>(argVal->getType()->getPointerElementType())->getName().str();
                if (sName.find("struct.") == 0) sName = sName.substr(7);
                if (sName == "String" || structGen->inheritsFrom(sName, "String")) {
                    Value* asStr = Builder.CreateBitCast(argVal, structGen->getStringPtrType());
                    Value* bufPtr = structGen->getMemberPtr(
                        Builder.CreateCall(TheModule->getOrInsertFunction("quirk_string_display",
                            FunctionType::get(asStr->getType(), {asStr->getType()}, false)), {asStr}),
                        "_buffer");
                    Value* buf = Builder.CreateLoad(Type::getInt8PtrTy(Context), bufPtr, "init_src_buf");
                    finalArgs.push_back(buf);
                    continue;
                }
            }

            if (argVal->getType()->isPointerTy() &&
                argVal->getType()->getPointerElementType()->isIntegerTy(8) &&
                expectedType->isPointerTy() &&
                expectedType->getPointerElementType()->isStructTy()) {
                // i8* → SomeStruct*. The i8* may be a genuine struct
                // pointer cast down (List/Map/Callable flowing through
                // Any slots) or it may be an Any-laundered value: a
                // tagged-int (inttoptr small_int) or an Any* heap
                // wrapper. A raw bitcast is correct for the first
                // shape but disastrous for the others — passing
                // `Gender.Other` (i32=2) through an Any-typed param
                // into a `default: String` slot lands a String*
                // pointing at address 0x2 and segfaults on the next
                // method dispatch.
                //
                // For String* targets specifically, route through
                // quirk_opaque_to_string — the runtime helper sniffs
                // the three shapes and always returns a real String*.
                // Other struct targets keep the bitcast because the
                // helper only handles strings; their misuse pattern
                // is the same hazard but the fix needs separate
                // per-type helpers (out of scope here).
                StructType* st = cast<StructType>(expectedType->getPointerElementType());
                std::string sName = st->getName().str();
                if (sName.find("struct.") == 0) sName = sName.substr(7);
                if (sName == "String") {
                    // Use the …_or_null variant so a literal-null arg
                    // stays null at the callee, instead of being wrapped
                    // as the 4-char string "null" (which would defeat
                    // any `default != null` guard the callee has).
                    Function* opaqueToStr = TheModule->getFunction("quirk_opaque_to_string_or_null");
                    if (!opaqueToStr) {
                        Type* retTy = PointerType::getUnqual(StructTypes["String"]);
                        FunctionType* ft = FunctionType::get(retTy, {Type::getInt8PtrTy(Context)}, false);
                        opaqueToStr = Function::Create(ft, Function::ExternalLinkage,
                                                       "quirk_opaque_to_string_or_null", TheModule.get());
                    }
                    argVal = Builder.CreateCall(opaqueToStr, {argVal}, "arg_unbox_str");
                } else {
                    // For struct types that have a known Any tag (List, Map,
                    // Tuple, Callable), route through the generic unwrap helper.
                    // It returns null on null input, null on mismatched
                    // Any-laundered shapes, and the direct pointer otherwise —
                    // the same safety net the String path has had since 2.2.7.
                    // ANY_LIST=5, MAP=6, TUPLE=9, CALLABLE=10 in types.h.
                    int anyTag = -1;
                    if      (sName == "List")     anyTag = 5;
                    else if (sName == "Map")      anyTag = 6;
                    else if (sName == "Tuple")    anyTag = 9;
                    else if (sName == "Callable") anyTag = 10;
                    if (anyTag >= 0) {
                        Function* unwrap = TheModule->getFunction("quirk_opaque_unwrap_or_null");
                        if (!unwrap) {
                            FunctionType* ft = FunctionType::get(
                                Type::getInt8PtrTy(Context),
                                {Type::getInt8PtrTy(Context),
                                 Type::getInt32Ty(Context),
                                 Type::getInt8PtrTy(Context)},
                                false);
                            unwrap = Function::Create(ft, Function::ExternalLinkage,
                                                     "quirk_opaque_unwrap_or_null", TheModule.get());
                        }
                        Value* tagConst = ConstantInt::get(Type::getInt32Ty(Context), anyTag);
                        Value* nameStr  = Builder.CreateGlobalStringPtr(sName);
                        Value* unwrapped = Builder.CreateCall(unwrap, {argVal, tagConst, nameStr}, "arg_unbox_" + sName);
                        argVal = Builder.CreateBitCast(unwrapped, expectedType);
                    } else {
                        // Struct types without a dedicated AnyTag (Set,
                        // Queue, File, user structs). Route through the
                        // untagged-check helper so Any-laundered Ints /
                        // mismatched Any wraps throw a clean TypeError
                        // instead of crashing on the first dereference.
                        Function* checkFn = TheModule->getFunction("quirk_opaque_check_struct_or_null");
                        if (!checkFn) {
                            FunctionType* ft = FunctionType::get(
                                Type::getInt8PtrTy(Context),
                                {Type::getInt8PtrTy(Context),
                                 Type::getInt8PtrTy(Context)},
                                false);
                            checkFn = Function::Create(ft, Function::ExternalLinkage,
                                                       "quirk_opaque_check_struct_or_null", TheModule.get());
                        }
                        Value* nameStr = Builder.CreateGlobalStringPtr(sName);
                        Value* checked = Builder.CreateCall(checkFn, {argVal, nameStr}, "arg_check_" + sName);
                        argVal = emitGenericGuard(Builder.CreateBitCast(checked, expectedType), sName);
                    }
                }
            } else {
                // General coercion fall-through: 8 cases (int↔int width,
                // int↔double, i8*↔int, i8*→String*, etc.) all live in
                // CoerceGen. Any→String was a fuzz-found gap (v5.3.3)
                // that landed in exactly this site AFTER StructGen —
                // consolidating means the fix now applies uniformly.
                argVal = quirk::coerceToType(argVal, expectedType, Context, Builder, TheModule.get());
            }
            finalArgs.push_back(argVal);
        }
    }
    
    void handleStatement(Node* node, Function* parentFunc) {
        if (Builder.GetInsertBlock()->getTerminator()) return;

        // Record the running line in this function's shadow frame, for
        // tracebacks. Only when the slot belongs to the function being
        // emitted (lambda / thunk bodies have none) and the statement is
        // from the same file (main's prologue also runs imported modules'
        // top-level code).
        if (curLineSlot && node->line > 0 &&
            (node->filePath.empty() || node->filePath == curLineFile ||
             canonPath(node->filePath) == canonPath(curLineFile))) {
            if (auto* inst = dyn_cast<Instruction>(curLineSlot);
                inst && inst->getFunction() == Builder.GetInsertBlock()->getParent())
                Builder.CreateStore(ConstantInt::get(Type::getInt32Ty(Context), node->line), curLineSlot);
        }

        // When --debug is on, give the runtime a chance to pause at each
        // statement. The hook is a no-op unless the user has armed step mode
        // or set a breakpoint, so the only overhead in debug builds is the
        // call itself. We skip Use/Nonlocal — they don't represent runnable
        // user code, and stopping on them would just be noise.
        if (debugMode && node->line > 0
            && !dynamic_cast<UseNode*>(node)
            && !dynamic_cast<NonlocalNode*>(node)) {
            FunctionCallee dbgHook = TheModule->getOrInsertFunction(
                "Debug_step_hook",
                Type::getVoidTy(Context),
                Type::getInt8PtrTy(Context),
                Type::getInt32Ty(Context));
            std::string fileStr = !node->filePath.empty() ? node->filePath
                               : !node->moduleName.empty() ? node->moduleName
                                                           : currentFilePath;
            if (fileStr.empty()) fileStr = "<unknown>";
            Value* fileVal = Builder.CreateGlobalStringPtr(fileStr);
            Builder.CreateCall(dbgHook,
                {fileVal, ConstantInt::get(Type::getInt32Ty(Context), node->line)});
        }

        // Identify node type for logging
        auto nodeTypeName = [&]() -> std::string {
            if (dynamic_cast<VarDeclNode*>(node))   return "VarDecl";
            if (dynamic_cast<CallNode*>(node))       return "Call";
            if (dynamic_cast<IfNode*>(node))         return "If";
            if (dynamic_cast<WhileNode*>(node))      return "While";
            if (dynamic_cast<ForNode*>(node))        return "For";
            if (dynamic_cast<ReturnNode*>(node))     return "Return";
            if (dynamic_cast<BreakNode*>(node))      return "Break";
            if (dynamic_cast<ContinueNode*>(node))   return "Continue";
            if (dynamic_cast<ThrowNode*>(node))      return "Throw";
            if (dynamic_cast<TryCatchNode*>(node))   return "TryCatch";
            if (dynamic_cast<MatchNode*>(node))       return "Match";
            if (dynamic_cast<WithNode*>(node))       return "With";
            if (dynamic_cast<UseNode*>(node))        return "Use";
            return "Unknown";
        };
        if (verbose) std::cerr << "[Codegen]   handleStatement: " << nodeTypeName() << "\n";

        if (auto u = dynamic_cast<UseNode*>(node)) handleUse(u);
        else if (auto nl = dynamic_cast<NonlocalNode*>(node)) {
            if (!nl->isGlobal) {
                // For each declared nonlocal var: box current value and move it to a GC heap cell.
                // Both this scope and any lambda that captures it will share the cell pointer.
                for (const auto& varName : nl->vars) promoteToNonlocalCell(varName);
            }
            // global: no-op for now (module-level mutable globals not yet supported)
        }
        else if (auto vdecl = dynamic_cast<VarDeclNode*>(node)) handleVarDecl(vdecl);
        else if (auto call = dynamic_cast<CallNode*>(node)) handleCall(call);
        else if (auto i = dynamic_cast<IfNode*>(node)) handleIf(i, parentFunc);
        else if (auto w = dynamic_cast<WhileNode*>(node)) handleWhile(w, parentFunc);
        else if (dynamic_cast<BreakNode*>(node)) {
            if (!flowGen->breakStack.empty()) {
                if (!flowGen->loopTryBase.empty())
                    flowGen->emitTryExits(flowGen->loopTryBase.back(), [this, parentFunc](Node* n) { handleStatement(n, parentFunc); });
                Builder.CreateBr(flowGen->breakStack.back());
                // Create a dead block so subsequent IR in this branch has an insert point
                BasicBlock* dead = BasicBlock::Create(Context, "after_break", parentFunc);
                Builder.SetInsertPoint(dead);
            }
        }
        else if (dynamic_cast<ContinueNode*>(node)) {
            if (!flowGen->continueStack.empty()) {
                if (!flowGen->loopTryBase.empty())
                    flowGen->emitTryExits(flowGen->loopTryBase.back(), [this, parentFunc](Node* n) { handleStatement(n, parentFunc); });
                Builder.CreateBr(flowGen->continueStack.back());
                // Create a dead block so subsequent IR in this branch has an insert point
                BasicBlock* dead = BasicBlock::Create(Context, "after_continue", parentFunc);
                Builder.SetInsertPoint(dead);
            }
        }
        else if (auto f = dynamic_cast<ForNode*>(node)) {
            // Sugar: `for v in EnumName` iterates the variants in
            // declaration order. Mirrors `for v in EnumName.variants`
            // exactly — same runtime helper, same lowering — just
            // saves the user the `.variants` suffix. Recognise the
            // bare-enum-name literal here and rewrite the iterable in
            // place to a MemberAccess so flowGen's normal path takes
            // over.
            if (auto* lit = dynamic_cast<LiteralNode*>(f->iterable.get())) {
                if (backedEnums.count(lit->value)) {
                    auto syntheticObj = std::make_unique<LiteralNode>(*lit);
                    auto memberAccess = std::make_unique<MemberAccessNode>(std::move(syntheticObj), "variants");
                    memberAccess->line = lit->line;
                    memberAccess->col  = lit->col;
                    memberAccess->filePath = lit->filePath;
                    f->iterable = std::move(memberAccess);
                }
            }

            // Special-case: range literal iterable → emit a simple counter loop
            if (auto* range = dynamic_cast<RangeLiteralNode*>(f->iterable.get())) {
                Value* startV = handleExpression(range->start.get());
                Value* endV   = handleExpression(range->end.get());
                if (!startV || !endV) return;
                Type* intTy = Type::getInt64Ty(Context);
                auto toInt = [&](Value* v) -> Value* {
                    if (v->getType()->isIntegerTy(64)) return v;
                    if (v->getType()->isIntegerTy()) return Builder.CreateSExt(v, intTy);
                    if (v->getType()->isPointerTy()) return quirk::decodeUntypedInt(Context, TheModule.get(), Builder, v);
                    return v;
                };
                startV = toInt(startV); endV = toInt(endV);

                // Allocate loop counter
                Function* curFn = Builder.GetInsertBlock()->getParent();
                IRBuilder<> entryB(&curFn->getEntryBlock(), curFn->getEntryBlock().begin());
                Value* counterSlot = entryB.CreateAlloca(intTy, nullptr, f->varName + "_range");
                Builder.CreateStore(startV, counterSlot);

                BasicBlock* condBB  = BasicBlock::Create(Context, "range_cond",  curFn);
                BasicBlock* bodyBB  = BasicBlock::Create(Context, "range_body",  curFn);
                BasicBlock* incBB   = BasicBlock::Create(Context, "range_inc",   curFn);
                BasicBlock* afterBB = BasicBlock::Create(Context, "range_after", curFn);

                // `continue` goes through the increment: it used to jump
                // straight to the condition, so the counter never moved
                // and `for i in 0..10 { if … { continue } }` never ended.
                flowGen->pushLoop(afterBB, incBB);

                Builder.CreateBr(condBB);
                Builder.SetInsertPoint(condBB);
                Value* counter = Builder.CreateLoad(intTy, counterSlot, f->varName);
                Value* cmp = Builder.CreateICmpSLT(counter, endV, "range_cmp");
                Builder.CreateCondBr(cmp, bodyBB, afterBB);

                Builder.SetInsertPoint(bodyBB);
                varGen->defineLocalVariable(f->varName, counter);
                for (auto& stmt : f->body) handleStatement(stmt.get(), curFn);
                if (!Builder.GetInsertBlock()->getTerminator()) Builder.CreateBr(incBB);
                Builder.SetInsertPoint(incBB);
                Value* next = Builder.CreateAdd(
                    Builder.CreateLoad(intTy, counterSlot),
                    ConstantInt::get(intTy, 1), "range_next");
                Builder.CreateStore(next, counterSlot);
                Builder.CreateBr(condBB);

                flowGen->popLoop();

                Builder.SetInsertPoint(afterBB);
                return;
            }

            if (auto* it = dynamic_cast<LiteralNode*>(f->iterable.get()))
                if (auto li = varListOfInterface.find(it->value); li != varListOfInterface.end())
                    varInterfaceTypes[f->varName] = li->second;
            flowGen->generateFor(
                f, parentFunc,
                [this](Node* n) { return this->handleExpression(n); },
                [this](const std::string& s, std::vector<Value*>& v) { return this->structGen->allocateAndInit(s, v); },
                [this, parentFunc](Node* n) { this->handleStatement(n, parentFunc); },
                varGen.get(),
                [this](const std::string& shortName) -> Function* {
                    if (Function* f = TheModule->getFunction(shortName)) return f;
                    if (functionDeclarations.count(shortName)) {
                        const std::string& ln = functionDeclarations[shortName]->linkageName;
                        if (!ln.empty()) return TheModule->getFunction(ln);
                    }
                    return nullptr;
                });
        }
        else if (auto wi = dynamic_cast<WithNode*>(node)) handleWith(wi, parentFunc);
        else if (auto t = dynamic_cast<TryCatchNode*>(node)) {
            flowGen->generateTryCatch(t, parentFunc, [this, parentFunc](Node* n) { this->handleStatement(n, parentFunc); }, varGen.get(), StructTypes, structHierarchy);
        }
        else if (auto mt = dynamic_cast<MatchNode*>(node)) {
            flowGen->generateMatch(mt, parentFunc,
                [this](Node* n) { return this->handleExpression(n); },
                [this, parentFunc](Node* n) { this->handleStatement(n, parentFunc); },
                [this](const std::string& name, Value* val) { varGen->defineLocalVariable(name, val); },
                [this](const std::string& typeName) -> int { return structGen->getTypeId(typeName); });
        }
        else if (auto th = dynamic_cast<ThrowNode*>(node)) {
            flowGen->generateThrow(th, parentFunc, 
                [this](Node* n) { return this->handleExpression(n); },
                StructTypes,
                [this](const std::string& s, std::vector<Value*>& v) { return this->structGen->allocateAndInit(s, v); }
            );
        }
        else if (auto ret = dynamic_cast<ReturnNode*>(node)) {
            // 1. Evaluate the expression FIRST while the shadow stack frame is still valid.
            Value* retVal = nullptr;
            if (ret->expression) {
                retVal = handleExpression(ret->expression.get());
                if (!retVal) return;
            }

            // Leaving the function from inside `try` blocks: pop their
            // handlers (and run their `finally`) — after the value, so an
            // exception it throws is still caught here.
            flowGen->emitTryExits(0, [this, parentFunc](Node* n) { handleStatement(n, parentFunc); });
            if (Builder.GetInsertBlock()->getTerminator()) return;   // a `finally` returned
            // `return` from main: report failed tasks nobody awaited (core/task.c).
            if (parentFunc->getName() == "main")
                Builder.CreateCall(TheModule->getOrInsertFunction("quirk_tasks_main_done", Type::getVoidTy(Context)));
            // 2. NOW safely pop the shadow stack frame.
            // --- NEW: INJECT SHADOW STACK POP ON EXPLICIT RETURN ---
            FunctionCallee popFrame = TheModule->getOrInsertFunction("quirk_pop_frame", Type::getVoidTy(Context));
            Builder.CreateCall(popFrame);
            // -------------------------------------------------------

            // 3. Emit the Return Instruction
            if (retVal) {
                if (parentFunc->getName() == "main") {
                    // main's C return is the process exit status (int).
                    if (retVal->getType()->isIntegerTy() && !retVal->getType()->isIntegerTy(1)) {
                        Builder.CreateRet(Builder.CreateSExtOrTrunc(retVal, Type::getInt32Ty(Context)));
                        return;
                    }
                    Builder.CreateRet(ConstantInt::get(Type::getInt32Ty(Context), 0));
                    return;
                }

                Type* expectedType = parentFunc->getReturnType();
                if (retVal->getType() != expectedType) {
                    if (retVal->getType()->isIntegerTy() && expectedType->isIntegerTy()) {
                        retVal = Builder.CreateIntCast(retVal, expectedType,
                                                       /*isSigned=*/!retVal->getType()->isIntegerTy(1));
                    }
                    // Int → Double widening on return. Sema already
                    // accepts `Int` where `Double` is declared (the
                    // `isCompatibleTypes` widening rule); Codegen
                    // needs to actually emit the conversion or LLVM
                    // rejects `ret i32` against a `double` signature.
                    else if (retVal->getType()->isIntegerTy() && expectedType->isDoubleTy()) {
                        retVal = Builder.CreateSIToFP(retVal, expectedType, "ret_int_to_dbl");
                    }
                    // Double → Int narrowing on return. Symmetric to
                    // the widening above; lossy but matches how
                    // explicit casts elsewhere behave.
                    else if (retVal->getType()->isDoubleTy() && expectedType->isIntegerTy()) {
                        retVal = Builder.CreateFPToSI(retVal, expectedType, "ret_dbl_to_int");
                    }
                    else if (retVal->getType()->isPointerTy() && retVal->getType()->getPointerElementType()->isIntegerTy(8) &&
                             expectedType->isPointerTy() && expectedType->getPointerElementType()->isStructTy()) {
                        StructType* st = cast<StructType>(expectedType->getPointerElementType());
                        std::string sName = st->getName().str();
                        if (sName.find("struct.") == 0) sName = sName.substr(7);
                        // Check for `return null` BEFORE the String unbox
                        // branch — otherwise quirk_opaque_to_string(null)
                        // produces the literal string "null", which makes
                        // `case null` arms at the call site silently miss.
                        // Nullable returns (`-> String?`, `-> User?`, etc.)
                        // need to propagate the null pointer as-is.
                        if (isa<ConstantPointerNull>(retVal)) {
                            retVal = ConstantPointerNull::get(cast<PointerType>(expectedType));
                        } else if (sName == "String") {
                            // The i8* here is a boxed value coming back from a
                            // void*-returning callsite (List.get, Map.get, an
                            // Any-typed Callable invocation, etc). It may be a
                            // String*, an Any*, or a tagged int. Wrapping it as
                            // a raw char* would treat the pointer bytes as the
                            // string contents — garbage. quirk_opaque_to_string
                            // sniffs the three shapes and returns a real String*.
                            // String literals never hit this branch: they are
                            // materialised as String* at the LiteralNode site.
                            Function* opaqueToStr = TheModule->getFunction("quirk_opaque_to_string");
                            if (!opaqueToStr) {
                                Type* retTy = PointerType::getUnqual(StructTypes["String"]);
                                FunctionType* ft = FunctionType::get(retTy, {Type::getInt8PtrTy(Context)}, false);
                                opaqueToStr = Function::Create(ft, Function::ExternalLinkage, "quirk_opaque_to_string", TheModule.get());
                            }
                            retVal = Builder.CreateCall(opaqueToStr, {retVal}, "ret_unbox_str");
                        } else if (sName != "Callable") {
                            // i8* (boxed) → struct*: bitcast (Callable handled
                            // by the boxToVoidPtr branch below for symmetry).
                            retVal = Builder.CreateBitCast(retVal, expectedType);
                        }
                    }
                    // i8* boxed result (from a Callable call OR a nonlocal-
                    // cell read) → unbox to a primitive scalar. Two
                    // encodings can show up:
                    //   - Legacy tagged int (low 32 bits = value) —
                    //     PtrToInt round-trips correctly.
                    //   - Any* heap-box (from v2.3.4 nonlocal-cell
                    //     boxing) — PtrToInt returns the pointer
                    //     address, NOT the contained int. Use
                    //     quirk_opaque_to_int which handles both.
                    // Was a regression in v2.3.4: `return count` from
                    // a lambda that captures a nonlocal Int counter
                    // gave the heap-Any pointer address as the
                    // returned int.
                    else if (retVal->getType()->isPointerTy()
                          && retVal->getType()->getPointerElementType()->isIntegerTy(8)
                          && expectedType->isIntegerTy()) {
                        Value* asInt = quirk::decodeUntypedInt(Context, TheModule.get(), Builder, retVal);
                        retVal = expectedType->isIntegerTy(64)
                            ? asInt
                            : Builder.CreateIntCast(asInt, expectedType, true);
                    }
                    else if (retVal->getType()->isPointerTy()
                          && retVal->getType()->getPointerElementType()->isIntegerTy(8)
                          && expectedType->isDoubleTy()) {
                        // Same Any*-vs-tagged-int issue for Double
                        // returns. quirk_opaque_to_double handles
                        // both encodings.
                        Type* i8p = Type::getInt8PtrTy(Context);
                        FunctionCallee toDbl = TheModule->getOrInsertFunction(
                            "quirk_opaque_to_double",
                            Type::getDoubleTy(Context), i8p);
                        retVal = Builder.CreateCall(toDbl, {retVal}, "ret_unbox_dbl");
                    }
                    // Returning from a lambda (i8* return): box the value
                    else if (expectedType == Type::getInt8PtrTy(Context)) {
                        retVal = boxToVoidPtr(retVal);
                    }
                    // Variant struct → union parent struct. `return
                    // Some(42)` from a function declared `-> Option`
                    // gives a `%Some*` retVal where expectedType is
                    // `%Option*`. Bitcast: the variant's first field
                    // (__type_id) matches the union base layout, so
                    // upcasting is layout-safe and preserves vtable
                    // dispatch. Without this, LLVM's tail-merge
                    // tries to phi `%Some*` and `%None*` against an
                    // `%Option*` result and the verifier rejects it.
                    else if (retVal->getType()->isPointerTy() &&
                             expectedType->isPointerTy() &&
                             retVal->getType()->getPointerElementType()->isStructTy() &&
                             expectedType->getPointerElementType()->isStructTy()) {
                        retVal = Builder.CreateBitCast(retVal, expectedType, "ret_variant_upcast");
                    }
                }
                Builder.CreateRet(retVal);
            } else {
                Type* rty = parentFunc->getReturnType();
                if (parentFunc->getName() == "main") Builder.CreateRet(ConstantInt::get(Type::getInt32Ty(Context), 0));
                // A bare `return` in a function that returns a value — a
                // lambda (`fn(req, res) { if ... { return } ... }`), whose
                // LLVM result is an untyped i8* — returns null / 0. It was
                // `ret void` there: an internal compiler error.
                else if (!rty->isVoidTy()) Builder.CreateRet(Constant::getNullValue(rty));
                else Builder.CreateRetVoid();
            }
        }
    }

    // Names updated by `s = s + e` / `s += e` (Sema's stringAppend) in a
    // body, descending into blocks but not into lambdas (other functions).
    static void collectStringAppends(const std::vector<std::unique_ptr<Node>>& body, std::set<std::string>& out) {
        for (const auto& st : body) {
            Node* n = st.get();
            if (auto* vd = dynamic_cast<VarDeclNode*>(n)) {
                if (vd->stringAppend)
                    if (auto* lit = dynamic_cast<LiteralNode*>(vd->lhs.get())) out.insert(lit->value);
            } else if (auto* i = dynamic_cast<IfNode*>(n)) {
                collectStringAppends(i->thenBranch, out);
                for (auto& b : i->elIfBranches) collectStringAppends(b.body, out);
                collectStringAppends(i->elseBranch, out);
            } else if (auto* w = dynamic_cast<WhileNode*>(n)) {
                collectStringAppends(w->body, out);
            } else if (auto* f = dynamic_cast<ForNode*>(n)) {
                collectStringAppends(f->body, out);
            } else if (auto* t = dynamic_cast<TryCatchNode*>(n)) {
                collectStringAppends(t->tryBlock, out);
                for (auto& c : t->catchBlocks) collectStringAppends(c.body, out);
                collectStringAppends(t->finallyBlock, out);
            } else if (auto* w2 = dynamic_cast<WithNode*>(n)) {
                collectStringAppends(w2->body, out);
            }
        }
    }

    // Before a body is compiled: one ownership flag (0) per appended name,
    // so every read of the name — wherever it is in the body — clears it.
    // `globalsToo`: top-level code, whose variables are module globals.
    void setupStringAppendFlags(const std::set<std::string>& names, Function* F, bool globalsToo) {
        Type* i32 = Type::getInt32Ty(Context);
        IRBuilder<> entry(&F->getEntryBlock(), F->getEntryBlock().begin());
        for (const auto& n : names) {
            AllocaInst* a = entry.CreateAlloca(i32, nullptr, n + "__owned");
            entry.CreateStore(ConstantInt::get(i32, 0), a);
            varGen->ownedLocal[n] = a;
            if (globalsToo && !varGen->ownedGlobal.count(n))
                varGen->ownedGlobal[n] = new GlobalVariable(*TheModule, i32, false, GlobalValue::InternalLinkage,
                                                            ConstantInt::get(i32, 0), n + "__owned");
        }
    }

    // `s = s + e` / `s += e` on a String variable that may hold the only
    // reference to its String: quirk_str_append extends it in place when the
    // ownership flag says so (linear appends instead of quadratic copies).
    // Returns false to use the ordinary path.
    bool tryStringAppend(VarDeclNode* vdecl) {
        auto* lit = dynamic_cast<LiteralNode*>(vdecl->lhs.get());
        if (!lit) return false;
        const std::string& name = lit->value;
        if (varGen->isNonlocal(name)) return false;
        Value* flag = nullptr;
        if (varGen->hasLocal(name)) {
            auto it = varGen->ownedLocal.find(name);
            if (it == varGen->ownedLocal.end() || it->second->getFunction() != Builder.GetInsertBlock()->getParent())
                return false;
            flag = it->second;
        } else {
            auto it = varGen->ownedGlobal.find(name);
            if (it == varGen->ownedGlobal.end() || !varGen->exists(name)) return false;
            flag = it->second;
        }
        Node* rhs = vdecl->expression.get();
        if (vdecl->op == "=")
            if (auto* bin = dynamic_cast<BinaryOpNode*>(rhs)) rhs = bin->right.get();
        Type* strPtr = StructTypes.count("String") ? PointerType::getUnqual(StructTypes["String"]) : nullptr;
        if (!strPtr) return false;
        varGen->suppressOwnedClear = true;
        Value* old = varGen->resolveVariable(name);
        varGen->suppressOwnedClear = false;
        if (!old || old->getType() != strPtr) return false;
        Value* ev = handleExpression(rhs);   // reads of `name` in here clear the flag
        if (!ev) return false;
        if (ev->getType() != strPtr) {
            if (!ev->getType()->isPointerTy()) return false;   // Sema said String; be safe
            ev = quirk::coerceToType(Builder.CreateBitCast(ev, Type::getInt8PtrTy(Context)), strPtr,
                                     Context, Builder, TheModule.get());
        }
        FunctionCallee app = TheModule->getOrInsertFunction("quirk_str_append", strPtr, strPtr, strPtr,
                                                           PointerType::getUnqual(Type::getInt32Ty(Context)));
        Value* res = Builder.CreateCall(app, {old, ev, flag}, name);
        varGen->suppressOwnedClear = true;
        varGen->updateLocalVariable(name, res);
        varGen->suppressOwnedClear = false;
        return true;
    }

    // The element type of local `name`'s stack slot (nullptr if none).
    Type* localSlotType(const std::string& name) {
        Value* slot = varGen->localSlot(name);
        if (!slot || !slot->getType()->isPointerTy()) return nullptr;
        return slot->getType()->getPointerElementType();
    }

    void handleVarDecl(VarDeclNode* vdecl) {
        if (vdecl->stringAppend && tryStringAppend(vdecl)) return;
        if (auto lhs = dynamic_cast<LiteralNode*>(vdecl->lhs.get())) {
            if (verbose) std::cerr << "[Codegen]     handleVarDecl: " << lhs->value << " (op: " << vdecl->op << ")\n";
            // `x: Shape = …` / `xs: List[Shape] = …` with an interface:
            // remember it for interface dispatch (emitInterfaceDispatch).
            const std::string& ann = vdecl->writtenAnnotation.empty() ? vdecl->typeAnnotation
                                                                      : vdecl->writtenAnnotation;
            if (interfaceMethods.count(ann)) varInterfaceTypes[lhs->value] = ann;
            if (ann.rfind("List[", 0) == 0 && ann.back() == ']') {
                std::string elem = ann.substr(5, ann.size() - 6);
                if (interfaceMethods.count(elem)) varListOfInterface[lhs->value] = elem;
            }
        }

        if (auto lhsLit = dynamic_cast<LiteralNode*>(vdecl->lhs.get())) {
            auto* rhs = dynamic_cast<LiteralNode*>(vdecl->expression.get());
            bool isFnRef = rhs && functionDeclarations.count(rhs->value) && !varGen->exists(rhs->value)
                           && vdecl->op != "+=" && vdecl->op != "-=";
            if (isFnRef) functionAliasVars[lhsLit->value] = rhs->value;
            else functionAliasVars.erase(lhsLit->value);
        }
        // Track Callable return types and variadic info for direct lambda invocation
        if (auto lambda = dynamic_cast<LambdaNode*>(vdecl->expression.get())) {
            if (auto lhsLit = dynamic_cast<LiteralNode*>(vdecl->lhs.get())) {
                if (!lambda->inferredReturnType.empty())
                    callableReturnTypes[lhsLit->value] = lambda->inferredReturnType;
                int varStart = -1;
                for (int pi = 0; pi < (int)lambda->params.size(); pi++) {
                    if (lambda->params[pi].isVariadic) { varStart = pi; break; }
                }
                variadicCallableStart[lhsLit->value] = varStart;
                bool local = varGen->isLocal(lhsLit->value) || !varGen->isGlobal(lhsLit->value);
                BasicBlock* bb = Builder.GetInsertBlock();
                callableOwner[lhsLit->value] = (!local || !bb || !bb->getParent())
                    ? std::string("<global>") : bb->getParent()->getName().str();
            }
        }

        Value* val = handleExpression(vdecl->expression.get());
        if (!val || val->getType()->isVoidTy()) return;

        // Tuple destructuring: (a, b) := tuple_expr
        // Multi-assign broadcast: a, b, c := value  (assigns same value to all)
        if (auto* tupLhs = dynamic_cast<TupleLiteralNode*>(vdecl->lhs.get())) {
            bool isTupleRhs = val->getType()->isPointerTy() && StructTypes.count("Tuple") &&
                              val->getType()->getPointerElementType() == StructTypes["Tuple"];

            if (!isTupleRhs) {
                // Broadcast: assign the same value to every LHS variable
                for (auto& elem : tupLhs->elements) {
                    auto* nameNode = dynamic_cast<LiteralNode*>(elem.get());
                    if (!nameNode) continue;
                    if (!varGen->exists(nameNode->value)) varGen->defineLocalVariable(nameNode->value, val);
                    else varGen->updateLocalVariable(nameNode->value, val);
                }
                return;
            }

            Function* getFn = TheModule->getFunction("Core_Collections_Tuple_Tuple___get");
            if (!getFn) {
                Type* tuplePtrTy = PointerType::getUnqual(StructTypes["Tuple"]);
                FunctionType* ft = FunctionType::get(Type::getInt8PtrTy(Context),
                    {tuplePtrTy, Type::getInt64Ty(Context)}, false);
                getFn = Function::Create(ft, Function::ExternalLinkage, "Core_Collections_Tuple_Tuple___get", TheModule.get());
            }
            if (getFn) {
                Type* idxTy = getFn->getFunctionType()->getParamType(1);
                for (int i = 0; i < (int)tupLhs->elements.size(); i++) {
                    auto* nameNode = dynamic_cast<LiteralNode*>(tupLhs->elements[i].get());
                    if (!nameNode) continue;
                    Value* elem = Builder.CreateCall(getFn,
                        {val, ConstantInt::get(idxTy, i)});
                    if (!varGen->exists(nameNode->value)) varGen->defineLocalVariable(nameNode->value, elem);
                    else varGen->updateLocalVariable(nameNode->value, elem);
                }
            }
            return;
        }

        if (!vdecl->typeAnnotation.empty()) {
            // Target type is explicitly Any — box the value
            if (vdecl->typeAnnotation == "Any") {
                val = emitBox(val);
            } else {
                Type* targetType = typeGen->getLLVMType(vdecl->typeAnnotation);

                // Nullable primitive/enum: target is i8* but the
                // *base* (non-nullable) is a value type. Box the
                // value into a heap Any (or pass through if it's
                // already a pointer / a null literal) so the i8*
                // slot can hold null OR a real value. The rest of
                // the existing coercion logic still runs against
                // the boxed pointer; for an i8* target the chain
                // becomes a no-op (val is already i8*).
                bool annoIsNullablePrim = false;
                if (vdecl->typeAnnotation.back() == '?') {
                    std::string base = vdecl->typeAnnotation.substr(
                        0, vdecl->typeAnnotation.size() - 1);
                    annoIsNullablePrim =
                        (base == "int" || base == "Int" ||
                         base == "bool" || base == "Bool" ||
                         base == "double" || base == "Double" ||
                         base == "char" || base == "Char" ||
                         enumVariants.count(base));
                }
                if (annoIsNullablePrim && val) {
                    Type* i8p = Type::getInt8PtrTy(Context);
                    if (val->getType()->isIntegerTy() ||
                        val->getType()->isDoubleTy()) {
                        val = emitBox(val);  // → Any* (struct.Any*)
                    }
                    if (val->getType() != i8p && val->getType()->isPointerTy()) {
                        val = Builder.CreateBitCast(val, i8p);
                    }
                    targetType = i8p;  // skip the non-nullable-target paths below
                }


                // Source is Any* and target is a concrete type — unbox
                if (isAnyType(val)) {
                    val = emitUnboxToType(val, targetType);
                }
                // Source is type-erased i8* (Map_get/List_get/lambda
                // result/Enum.parse(...)).
                else if (val->getType()->isPointerTy() &&
                         val->getType()->getPointerElementType()->isIntegerTy(8)) {
                    if (targetType->isIntegerTy(64) || targetType->isIntegerTy(32) || targetType->isDoubleTy()) {
                        // Route through emitUnboxToType so heap-Any-boxed
                        // values unbox correctly. The previous shortcut
                        // PtrToInt(i8*, i32) only worked for tagged-int
                        // pointers (`inttoptr small_int`); for a real
                        // Any* heap allocation it returned the heap
                        // address as an int — garbage.
                        val = emitUnboxToType(val, targetType);
                    } else if (targetType->isIntegerTy(1)) {
                        // `b: Bool = list_of_bools[0]`: the value's truth (a
                        // boxed Bool isn't a tagged int — its low bit was 0).
                        val = quirk::coerceToType(val, targetType, Context, Builder, TheModule.get());
                    } else if (targetType->isIntegerTy())
                        val = Builder.CreatePtrToInt(val, targetType);
                    else if (targetType->isPointerTy() && targetType->getPointerElementType()->isStructTy()) {
                        // Struct-pointer target from an i8* source (the
                        // canonical shape returned by Map.get / List.get
                        // / lambda return / Any-typed slot). Route
                        // through emitUnboxToType so a heap-Any-boxed
                        // value gets its `ptr` field extracted via
                        // `quirk_opaque_to_struct`; a raw struct
                        // pointer passes through unchanged. Bare
                        // bitcast (the previous behaviour) was wrong
                        // for Any-wrapped values — it aligned the
                        // Any's `tag` field with the target struct's
                        // first field, corrupting every access.
                        val = emitUnboxToType(val, targetType);
                    }
                }
                // General numeric/pointer coercions
                else if (val->getType() != targetType) {
                    if (val->getType()->isIntegerTy() && targetType->isPointerTy())
                        val = encodeUntypedInt(val, targetType);
                    else if (val->getType()->isPointerTy() && targetType->isPointerTy())
                        val = Builder.CreateBitCast(val, targetType);
                    else if (val->getType()->isIntegerTy() && targetType->isDoubleTy())
                        val = Builder.CreateSIToFP(val, targetType);
                }
            }
        }

        // --- NEW: Helper to safely apply +=, -=, etc. including String concatenation ---
        auto applyCompoundAssignment = [&](std::string op, Value* wasVal, Value* newVal) -> Value* {
            if (op == "+=") {
                // 1. Check if the target is already a String struct
                if (wasVal->getType()->isPointerTy() && wasVal->getType()->getPointerElementType()->isStructTy()) {
                    StructType* st = cast<StructType>(wasVal->getType()->getPointerElementType());
                    if (st->getName().contains("String")) {
                        Function* addFunc = TheModule->getFunction("Core_String_String___add");
                        if (addFunc) return Builder.CreateCall(addFunc, {wasVal, newVal});
                    }
                }
                
                // 2. NEW FIX: Target is a raw C-String (i8*). Box it safely!
                if (wasVal->getType()->isPointerTy() && wasVal->getType()->getPointerElementType()->isIntegerTy(8)) {
                    std::vector<Value*> boxArgs = {wasVal};
                    Value* boxedStr = structGen->allocateAndInit("String", boxArgs);
                    Function* addFunc = TheModule->getFunction("Core_String_String___add");
                    if (addFunc) return Builder.CreateCall(addFunc, {boxedStr, newVal});
                }

                // 3. Fallback to standard MathGen for numbers
                return mathGen->generateBinaryOp("+", wasVal, newVal);
            }
            if (op == "-=") return mathGen->generateBinaryOp("-", wasVal, newVal);
            if (op == "*=") return mathGen->generateBinaryOp("*", wasVal, newVal);
            if (op == "/=") return mathGen->generateBinaryOp("/", wasVal, newVal);
            if (op == "%=") return mathGen->generateBinaryOp("%", wasVal, newVal);
            if (op == "&=" || op == "|=" || op == "^=" || op == "<<=" || op == ">>=")
                return mathGen->generateBinaryOp(op.substr(0, op.size() - 1), wasVal, newVal);
            return newVal;
        };
        // -------------------------------------------------------------------------------

        if (auto lhs = dynamic_cast<LiteralNode*>(vdecl->lhs.get())) {
            
            Value* wasVal = val; 
            if (varGen->exists(lhs->value)) {
                wasVal = varGen->resolveVariable(lhs->value); 
                
                // A shared (nonlocal / closure-captured) variable reads back
                // untyped (i8*): unbox it to the operand's type first —
                // applyCompoundAssignment took any i8* for a C string, so
                // `count += 10` in a closure concatenated text.
                Type* i8pTy = Type::getInt8PtrTy(Context);
                if (vdecl->op != "=" && vdecl->op != ":=" && varGen->isNonlocal(lhs->value) &&
                    wasVal && wasVal->getType() == i8pTy && val) {
                    Type* nt = val->getType();
                    bool isStr = nt->isPointerTy() && nt->getPointerElementType()->isStructTy() &&
                                 StructTypes.count("String") && nt->getPointerElementType() == StructTypes["String"];
                    if (isStr && vdecl->op == "+=") {
                        FunctionCallee toStr = TheModule->getOrInsertFunction("quirk_opaque_to_string",
                            PointerType::getUnqual(StructTypes["String"]), i8pTy);
                        wasVal = Builder.CreateCall(toStr, {wasVal});
                    } else if (nt->isIntegerTy() || nt->isDoubleTy()) {
                        wasVal = emitUnboxToType(wasVal, nt);
                    }
                }
                // --- NEW: Use helper for Local Variables ---
                val = applyCompoundAssignment(vdecl->op, wasVal, val);
            }

            // Module-scope declaration: materialise the binding as an LLVM
            // GlobalVariable so every function (not just main) can see it.
            // We only create one on the *first* definition; subsequent
            // `=` assignments in this scope route through updateLocalVariable
            // which now knows how to write through to the global.
            // (a declaration — `:=`, `name: T = ...` — in a module without
            // its own: a new one, though another module has that name)
            bool moduleDecl = inModuleScope && (vdecl->op == ":=" || !vdecl->typeAnnotation.empty())
                              && !varGen->hasOwnGlobal(lhs->value) && !varGen->hasLocal(lhs->value);
            if (inModuleScope && (!varGen->exists(lhs->value) || moduleDecl)) {
                Type* gvTy = val->getType();
                Constant* initVal = Constant::getNullValue(gvTy);
                GlobalVariable* gv = new GlobalVariable(
                    *TheModule, gvTy, /*isConstant=*/false,
                    GlobalValue::InternalLinkage, initVal, lhs->value);
                Builder.CreateStore(val, gv);
                varGen->defineGlobal(lhs->value, gv);
            } else if (!inModuleScope && (vdecl->op == ":=" || !vdecl->typeAnnotation.empty())
                       && !varGen->hasLocal(lhs->value)) {
                // (`name: T = value` is a declaration too: it shadows a
                // global just like `:=` instead of writing through it.)
                // Inside a function body, a fresh `name := value`
                // declaration always creates a LOCAL that shadows any
                // module-level same-named binding. Without this guard,
                // a stdlib method whose body does `n := self.length()`
                // ends up writing its Int return through the user's
                // top-level `n := "alex"` global slot, leaving the
                // global typed String* but storing an Int — and
                // downstream `i < n` ICmp-mismatches in the LLVM
                // verifier.
                varGen->defineLocalVariable(lhs->value, val);
            } else if (!varGen->exists(lhs->value)) {
                varGen->defineLocalVariable(lhs->value, val);
            } else if (!inModuleScope && (vdecl->op == ":=" || !vdecl->typeAnnotation.empty())
                       && varGen->hasLocal(lhs->value) && !varGen->isNonlocal(lhs->value)
                       && localSlotType(lhs->value) != val->getType()) {
                // A declaration of another type: a new binding, not a
                // write into the old slot. `n: String` inside a loop, then
                // `n := 5` after it, converted 5 to the String slot.
                varGen->defineLocalVariable(lhs->value, val);
            } else {
                // `v = x` with `x: Any` (or untyped) into a struct-typed local:
                // unbox it as a declaration does (`v: T = x`). A bitcast read
                // the Any box as the struct — `self` garbage in its methods.
                Type* slotTy = vdecl->op == "=" && !inModuleScope && varGen->hasLocal(lhs->value)
                               && !varGen->isNonlocal(lhs->value) ? localSlotType(lhs->value) : nullptr;
                if (slotTy && val && val->getType() != slotTy && slotTy->isPointerTy()
                    && slotTy->getPointerElementType()->isStructTy()
                    && cast<StructType>(slotTy->getPointerElementType())->getName() != "Any"
                    && cast<StructType>(slotTy->getPointerElementType())->getName() != "struct.Any") {
                    bool opaque = val->getType()->isPointerTy() && val->getType()->getPointerElementType()->isIntegerTy(8);
                    if (isAnyType(val) || opaque) val = emitUnboxToType(val, slotTy);
                }
                varGen->updateLocalVariable(lhs->value, val);
            }

            // Track enum type for .str() / .value calls.
            //   x := Gender.Male      → MemberAccess(Gender, Male)
            //   x := Gender("Male")   → Call(callee=Gender, ...)
            // Both shapes bind x to a Gender ordinal; the codegen needs
            // to remember which enum so `.value` knows which packed
            // global to look up.
            if (auto* rhsMember = dynamic_cast<MemberAccessNode*>(vdecl->expression.get())) {
                if (auto* rhsLit = dynamic_cast<LiteralNode*>(rhsMember->object.get())) {
                    if (enumVariants.count(rhsLit->value)) {
                        varEnumTypes[lhs->value] = rhsLit->value;
                    }
                }
            } else if (auto* rhsCall = dynamic_cast<CallNode*>(vdecl->expression.get())) {
                if (auto* rhsLit = dynamic_cast<LiteralNode*>(rhsCall->callee.get())) {
                    if (backedEnums.count(rhsLit->value)) {
                        varEnumTypes[lhs->value] = rhsLit->value;
                    }
                }
            }

        } else if (auto member = dynamic_cast<MemberAccessNode*>(vdecl->lhs.get())) {
            Value* objPtr = handleExpression(member->object.get());
            if (objPtr->getType()->isPointerTy() && objPtr->getType()->getPointerElementType()->isPointerTy())
                objPtr = Builder.CreateLoad(objPtr->getType()->getPointerElementType(), objPtr);

            // `x.field = v` on an untyped value (Sema set dynFieldType):
            // switch on its runtime type over the structs with that field.
            if (!member->dynFieldType.empty() && objPtr->getType()->isPointerTy() &&
                objPtr->getType()->getPointerElementType()->isIntegerTy(8)) {
                std::vector<std::string> owners;
                for (const auto& [name, st] : StructTypes)
                    if (structGen->isVtableEligible(name) && structGen->hasField(name, member->memberName))
                        owners.push_back(name);
                if (!owners.empty()) {
                    std::sort(owners.begin(), owners.end());
                    Type* i8p = Type::getInt8PtrTy(Context);
                    Type* i32 = Type::getInt32Ty(Context);
                    objPtr = Builder.CreateCall(TheModule->getOrInsertFunction("quirk_unwrap_any_obj", i8p, i8p), {objPtr}, "dynset_obj");
                    FunctionCallee typeOf = TheModule->getOrInsertFunction("quirk_type_id_of", i32, i8p);
                    Value* tid = Builder.CreateCall(typeOf, {objPtr}, "dynset_tid");
                    Function* fn = Builder.GetInsertBlock()->getParent();
                    BasicBlock* noneBB = BasicBlock::Create(Context, "dynset_none", fn);
                    BasicBlock* doneBB = BasicBlock::Create(Context, "dynset_done", fn);
                    SwitchInst* sw = Builder.CreateSwitch(tid, noneBB, (unsigned)owners.size());
                    for (const auto& name : owners) {
                        BasicBlock* bb = BasicBlock::Create(Context, "dynset_" + name, fn);
                        sw->addCase(Builder.getInt32(structGen->objectTypeId(name)), bb);
                        Builder.SetInsertPoint(bb);
                        Value* typed = Builder.CreateBitCast(objPtr, PointerType::getUnqual(StructTypes[name]));
                        Value* fieldPtr = structGen->getMemberPtr(typed, member->memberName);
                        Type* fieldType = fieldPtr->getType()->getPointerElementType();
                        Value* v = val;
                        if (vdecl->op != "=") {
                            Value* was = Builder.CreateLoad(fieldType, fieldPtr, "dynset_was");
                            Value* rhs = v;
                            if (rhs->getType() != fieldType && !(fieldType->isPointerTy() && rhs->getType()->isPointerTy()))
                                rhs = quirk::coerceToType(rhs, fieldType, Context, Builder, TheModule.get());
                            v = applyCompoundAssignment(vdecl->op, was, rhs);
                        }
                        if (v->getType() != fieldType) {
                            if (v->getType()->isPointerTy() && v->getType()->getPointerElementType()->isIntegerTy(8) &&
                                (fieldType->isIntegerTy() || fieldType->isDoubleTy() ||
                                 (fieldType->isPointerTy() && fieldType->getPointerElementType()->isStructTy())))
                                v = emitUnboxToType(v, fieldType);
                            else
                                v = quirk::coerceToType(v, fieldType, Context, Builder, TheModule.get());
                        }
                        Builder.CreateStore(v, fieldPtr);
                        Builder.CreateBr(doneBB);
                    }
                    Builder.SetInsertPoint(noneBB);
                    FunctionCallee thrower = TheModule->getOrInsertFunction("quirk_throw_exception",
                        Type::getVoidTy(Context), i8p, i8p);
                    Value* isNull = Builder.CreateICmpEQ(objPtr, ConstantPointerNull::get(cast<PointerType>(i8p)));
                    Value* msg = Builder.CreateSelect(isNull,
                        Builder.CreateGlobalStringPtr("null has no field '" + member->memberName + "'"),
                        Builder.CreateGlobalStringPtr("value has no field '" + member->memberName +
                                                      "' (it isn't one of the structs that define it)"));
                    Builder.CreateCall(thrower, {Builder.CreateGlobalStringPtr("TypeError"), msg});
                    Builder.CreateUnreachable();
                    Builder.SetInsertPoint(doneBB);
                    return;
                }
            }

            if (structGen->getMemberPtr(objPtr, member->memberName)) guardReceiver(member->object.get(), objPtr, "set", member->memberName);
            Value* memberPtr = structGen->getMemberPtr(objPtr, member->memberName);
            if (memberPtr) {
                Type* fieldType = memberPtr->getType()->getPointerElementType();
                
                Value* wasVal = Builder.CreateLoad(fieldType, memberPtr, "was_val");

                // --- NEW: Use helper for Struct Members ---
                val = applyCompoundAssignment(vdecl->op, wasVal, val);

                if (val->getType() != fieldType) {
                    if (val->getType()->isPointerTy() && 
                        val->getType()->getPointerElementType()->isIntegerTy(8) &&
                        fieldType->isPointerTy() && 
                        fieldType->getPointerElementType()->isStructTy()) {
                        
                        StructType* st = cast<StructType>(fieldType->getPointerElementType());
                        std::string sName = st->getName().str();
                        if (sName.find("struct.") == 0) sName = sName.substr(7);
                        if (sName == "String") {
                            std::vector<Value*> boxArgs = {val};
                            val = structGen->allocateAndInit("String", boxArgs);
                        } else {
                            val = Builder.CreateBitCast(val, fieldType);
                        }
                    }
                    else if (val->getType()->isIntegerTy() && fieldType->isIntegerTy()) val = Builder.CreateIntCast(val, fieldType, true);
                    else if (val->getType()->isPointerTy() && fieldType->isPointerTy()) val = Builder.CreateBitCast(val, fieldType);
                    else if (val->getType()->isIntegerTy() && fieldType->isPointerTy()) val = encodeUntypedInt(val, fieldType);
                    else if (val->getType()->isIntegerTy() && fieldType->isDoubleTy()) val = Builder.CreateSIToFP(val, fieldType);
                    // Double → Int field. Sema allows the assignment
                    // when the param is declared Double and the field
                    // is Int (technically a narrowing, but it slips
                    // through `isCompatibleTypes`'s widening branch
                    // because either direction goes through "numeric").
                    // Without the FPToSI here, Codegen emits
                    // `store double, i32*` and LLVM's verifier rejects.
                    else if (val->getType()->isDoubleTy() && fieldType->isIntegerTy()) val = Builder.CreateFPToSI(val, fieldType);
                    // i8* (Any-laundered value, e.g. list.get(i)) → Int / Double field.
                    // Without this, Codegen tried `store i8* into i32*` and the
                    // verifier aborted with "Stored value type does not match pointer".
                    // emitUnboxToType handles the Any* heap-wrap path AND the
                    // raw-tagged-int path.
                    else if (val->getType()->isPointerTy() &&
                             val->getType()->getPointerElementType()->isIntegerTy(8) &&
                             (fieldType->isIntegerTy(64) || fieldType->isIntegerTy(32) || fieldType->isDoubleTy())) {
                        val = emitUnboxToType(val, fieldType);
                    }
                    // i8* → Bool (i1) field. Route through
                    // quirk_any_as_bool — the same helper used for
                    // truthy-check on i8* values in if/while
                    // conditions. Sema permits the assignment
                    // because Any widens to anything; without this
                    // Codegen tried a raw `bitcast i8* to i1`,
                    // which the verifier rejects.
                    else if (val->getType()->isPointerTy() &&
                             val->getType()->getPointerElementType()->isIntegerTy(8) &&
                             fieldType->isIntegerTy(1)) {
                        Type* i8p = Type::getInt8PtrTy(Context);
                        FunctionCallee toBool = TheModule->getOrInsertFunction(
                            "quirk_any_as_bool",
                            Type::getInt32Ty(Context), i8p);
                        Value* asI32 = Builder.CreateCall(toBool, {val}, "field_unbox_bool");
                        val = Builder.CreateICmpNE(
                            asI32, ConstantInt::get(Type::getInt32Ty(Context), 0));
                    }
                }
                
                Builder.CreateStore(val, memberPtr); 

            }
        } else if (auto binOp = dynamic_cast<BinaryOpNode*>(vdecl->lhs.get())) {
            // ... (keep your existing Array [] assignment logic here)
            if (binOp->op == "[]") {
                Value* ptr = handleExpression(binOp->left.get());
                Value* index = handleExpression(binOp->right.get());

                if (ptr->getType()->isPointerTy() && ptr->getType()->getPointerElementType()->isStructTy()) {
                    StructType* st = cast<StructType>(ptr->getType()->getPointerElementType());
                    std::string structName = st->getName().str();
                    if (structName.find("struct.") == 0) structName = structName.substr(7);

                    Function* func = TheModule->getFunction(structName + "___set");
                    // Linkage name fallback: e.g. "Map___set" → "Core_Collections_Map_Map___set"
                    if (!func) {
                        std::string key = structName + "___set";
                        if (functionDeclarations.count(key)) {
                            const std::string& ln = functionDeclarations[key]->linkageName;
                            if (!ln.empty()) func = TheModule->getFunction(ln);
                        }
                    }
                    if (func) {
                        if (func->arg_size() >= 2) {
                            Type* keyType = func->getFunctionType()->getParamType(1);
                            if (index->getType()->isPointerTy() && index->getType()->getPointerElementType()->isIntegerTy(8) &&
                                keyType->isPointerTy() && keyType->getPointerElementType()->isStructTy()) {
                                StructType* paramSt = cast<StructType>(keyType->getPointerElementType());
                                if (paramSt->getName().str().find("String") != std::string::npos) {
                                    std::vector<Value*> args = {index};
                                    index = structGen->allocateAndInit("String", args);
                                }
                            }
                            // `xs[i] = v` with an untyped `i` (a lambda parameter): unbox it.
                            if (keyType->isIntegerTy() && index->getType()->isPointerTy())
                                index = quirk::decodeUntypedInt(Context, TheModule.get(), Builder,
                                    Builder.CreateBitCast(index, Type::getInt8PtrTy(Context)));
                            if (keyType->isIntegerTy() && index->getType()->isIntegerTy()
                                && index->getType() != keyType)
                                index = Builder.CreateSExtOrTrunc(index, keyType);
                        }

                        if (func->arg_size() >= 3) {
                            Type* valType = func->getFunctionType()->getParamType(2);
                            if (val->getType() != valType) {
                                if (val->getType()->isIntegerTy() && valType->isPointerTy()) val = encodeUntypedInt(val, valType);
                                else if (val->getType()->isPointerTy() && valType->isPointerTy()) val = Builder.CreateBitCast(val, valType);
                            }
                        }
                        Builder.CreateCall(func, {ptr, index, val});
                        return;
                    }
                }
                
                // Untyped receiver: the runtime picks List / Map (was a raw store).
                if (ptr->getType()->isPointerTy() && ptr->getType()->getPointerElementType()->isIntegerTy(8)) {
                    Type* i8p = Type::getInt8PtrTy(Context);
                    FunctionCallee setFn = TheModule->getOrInsertFunction("quirk_opaque_set_index",
                        Type::getVoidTy(Context), i8p, i8p, i8p);
                    Builder.CreateCall(setFn, {ptr, boxToVoidPtr(index), boxToVoidPtr(val)});
                    return;
                }
                if (val->getType()->isPointerTy()) {
                    ptr = Builder.CreateBitCast(ptr, PointerType::getUnqual(Type::getInt8PtrTy(Context)));
                    Value* elementPtr = Builder.CreateGEP(Type::getInt8PtrTy(Context), ptr, index);
                    Builder.CreateStore(val, elementPtr);
                    return;
                }
                if (val->getType()->isIntegerTy()) {
                    Value* boxedVal = encodeUntypedInt(val, Type::getInt8PtrTy(Context));
                    ptr = Builder.CreateBitCast(ptr, PointerType::getUnqual(Type::getInt8PtrTy(Context)));
                    Value* elementPtr = Builder.CreateGEP(Type::getInt8PtrTy(Context), ptr, index);
                    Builder.CreateStore(boxedVal, elementPtr);
                    return;
                }
                ptr = Builder.CreateBitCast(ptr, PointerType::getUnqual(val->getType()));
                Builder.CreateStore(val, Builder.CreateGEP(val->getType(), ptr, index));
            }
        }
    }

    void handleIf(IfNode* node, Function* parentFunc) {
        if (verbose) std::cerr << "[Codegen]     handleIf\n";
        flowGen->generateIf(node, parentFunc,
            [this](Node* n) -> Value* {
                Value* cond = this->handleExpression(n);
                if (!cond) {
                    if (verbose) std::cerr << "[Codegen] WARNING: if-condition evaluated to nullptr, defaulting to false\n";
                    return ConstantInt::getFalse(Context);
                }
                return cond;
            },
            [this, parentFunc](Node* n) { this->handleStatement(n, parentFunc); });
    }

    // ===================================================
    //  Any helpers
    // ===================================================

    bool isAnyType(Value* v) {
        if (!v || !v->getType()->isPointerTy()) return false;
        Type* el = v->getType()->getPointerElementType();
        if (!el->isStructTy()) return false;
        std::string name = cast<StructType>(el)->getName().str();
        return name == "Any" || name == "struct.Any";
    }

    // Emit a box_* call wrapping val into Any*
    Value* emitBox(Value* v) {
        if (!v) return Constant::getNullValue(Type::getInt8PtrTy(Context));
        if (isAnyType(v)) return v; // already boxed
        // Raw i8* (the universal opaque shape — inline-tag int, heap
        // Any*, String*, anything from `__get` / `Map.get` / lambda
        // returns) is already a valid Any payload: every
        // `quirk_opaque_to_*` decoder accepts i8* and dispatches on
        // the runtime tag. Re-boxing as `Any_box_string` (the old
        // fallback for "i8* that isn't a struct") corrupts the
        // value — a tagged-int Int 3 came out as a heap Any-of-String
        // "3", and `ai: Int := a` then quirk_opaque_to_int'd the
        // string-tagged wrapper and returned 0.
        if (v->getType()->isPointerTy() &&
            v->getType()->getPointerElementType()->isIntegerTy(8)) {
            return v;
        }

        Type* ty = v->getType();

        auto callBox = [&](const std::string& fname, std::vector<Value*> args) -> Value* {
            Function* f = TheModule->getFunction(fname);
            if (f) return Builder.CreateCall(f, args);
            return Constant::getNullValue(PointerType::getUnqual(StructTypes.count("Any") ? (Type*)StructTypes["Any"] : (Type*)Type::getInt8Ty(Context)));
        };

        if (ty->isIntegerTy(1)) {
            Value* ext = Builder.CreateZExt(v, Type::getInt32Ty(Context));
            return callBox("Core_Primitives_Any_box_bool", {ext});
        }
        if (ty->isIntegerTy(8)) {
            Value* ext = Builder.CreateZExt(v, Type::getInt32Ty(Context));
            return callBox("Core_Primitives_Any_box_char", {ext});
        }
        if (ty->isIntegerTy()) {
            Value* c = Builder.CreateIntCast(v, Type::getInt64Ty(Context), true);
            return callBox("Core_Primitives_Any_box_int", {c});
        }
        if (ty->isDoubleTy()) return callBox("Core_Primitives_Any_box_double", {v});

        if (ty->isPointerTy()) {
            Type* el = ty->getPointerElementType();
            if (el->isStructTy()) {
                std::string name = cast<StructType>(el)->getName().str();
                if (name.find("struct.") == 0) name = name.substr(7);
                { size_t d = name.find('.'); if (d != std::string::npos && std::isdigit((unsigned char)name[d+1])) name = name.substr(0, d); }
                // Already Any* — pass through
                if (name == "Any") return v;
                // box_* are declared as i8*(i8*) — must bitcast struct ptr to i8* first
                Value* asPtr = Builder.CreateBitCast(v, Type::getInt8PtrTy(Context));
                if (name.find("String") != std::string::npos) return callBox("Core_Primitives_Any_box_string", {asPtr});
                if (name.find("List")   != std::string::npos) return callBox("Core_Primitives_Any_box_list",   {asPtr});
                if (name.find("Map")    != std::string::npos) return callBox("Core_Primitives_Any_box_map",    {asPtr});
                if (name.find("Tuple")  != std::string::npos) return callBox("Core_Primitives_Any_box_tuple",  {asPtr});
                // A function stays a function (`h: Any = f`; it used to become f's text).
                if (name == "Callable") return callBox("Core_Primitives_Any_box_callable", {asPtr});
                // Other struct — call __str, walking up the inheritance hierarchy
                auto findStrFunc = [&](const std::string& typeName) -> Function* {
                    Function* f = TheModule->getFunction(typeName + "___str");
                    if (!f) { std::string sfx = typeName + "___str"; for (auto& F : *TheModule) if (F.getName().endswith(sfx)) { f = &F; break; } }
                    if (!f) f = TheModule->getFunction(typeName + "__str");
                    if (!f) f = TheModule->getFunction(typeName + "___repr");
                    if (!f) f = TheModule->getFunction(typeName + "__repr");
                    return f;
                };
                Function* strFunc = findStrFunc(name);
                Value* strSelf = v;
                if (!strFunc) {
                    // Walk inheritance hierarchy
                    std::string current = name;
                    while (!strFunc && structHierarchy.count(current) && !structHierarchy[current].empty()) {
                        current = structHierarchy[current][0];
                        strFunc = findStrFunc(current);
                        if (strFunc && StructTypes.count(current))
                            strSelf = Builder.CreateBitCast(v, PointerType::getUnqual(StructTypes[current]));
                    }
                }
                strFunc = structGen->virtualStr(name, strFunc);   // subclass __str
                if (strFunc) {
                    Value* strObj = Builder.CreateCall(strFunc, {strSelf});
                    if (strObj->getType()->isPointerTy() &&
                        strObj->getType()->getPointerElementType()->isIntegerTy(8)) {
                        std::vector<Value*> args = {strObj};
                        strObj = structGen->allocateAndInit("String", args);
                    }
                    return callBox("Core_Primitives_Any_box_string", {Builder.CreateBitCast(strObj, Type::getInt8PtrTy(Context))});
                }
                return callBox("Core_Primitives_Any_box_ptr", {asPtr});
            }
            if (el->isIntegerTy(8)) {
                // raw i8* — may be String*, Any*, or tagged integer; convert safely
                Function* opaqueToStr = TheModule->getFunction("quirk_opaque_to_string");
                if (!opaqueToStr) {
                    Type* retTy = StructTypes.count("String")
                        ? (Type*)PointerType::getUnqual(StructTypes["String"])
                        : (Type*)Type::getInt8PtrTy(Context);
                    FunctionType* ft = FunctionType::get(retTy, {Type::getInt8PtrTy(Context)}, false);
                    opaqueToStr = Function::Create(ft, Function::ExternalLinkage, "quirk_opaque_to_string", TheModule.get());
                }
                Value* strObj = Builder.CreateCall(opaqueToStr, {v});
                return callBox("Core_Primitives_Any_box_string", {Builder.CreateBitCast(strObj, Type::getInt8PtrTy(Context))});
            }
        }
        return callBox("Core_Primitives_Any_box_null", {});
    }

    // An Int stored in an untyped (i8*) slot, via boxIntToOpaque (inline
    // when it fits in 32 bits, else boxed; 0 → the shared boxed zero, so
    // a Map value 0 doesn't read back as null); a Bool as a boxed Bool.
    // Char keeps the plain inline encoding.
    Value* encodeUntypedInt(Value* v, Type* target) {
        // Bool (i1) too: boxIntToOpaque boxes it as a Bool — inline, `false`
        // would be the null pointer.
        if (v->getType()->isIntegerTy(64) || v->getType()->isIntegerTy(32) || v->getType()->isIntegerTy(1))
            return quirk::boxIntToOpaque(Context, TheModule.get(), Builder, v, target);
        return Builder.CreateIntToPtr(v, target);
    }

    // String literal → one shared, statically allocated String per
    // distinct text in the module. Strings are immutable (no runtime
    // path writes a String's fields after __init), so a literal needn't
    // be a fresh GC_malloc + __init (which strdup'd the text) every time
    // it is evaluated — `"k" + i.str()` in a loop allocated three
    // objects per iteration for the "k" alone.
    std::map<std::string, Constant*> stringConstants;
    Value* emitStringConstant(const std::string& text) {
        auto it = stringConstants.find(text);
        if (it != stringConstants.end()) return it->second;
        StructType* strTy = StructTypes.count("String") ? StructTypes["String"] : nullptr;
        if (!strTy || strTy->isOpaque() || strTy->getNumElements() != 2) {
            std::vector<Value*> args = {Builder.CreateGlobalStringPtr(text)};
            return structGen->allocateAndInit("String", args);
        }
        // The text's real length: a literal keeps embedded NULs ("a\0b"
        // is 3 long), like strings built at runtime.
        size_t len = text.size();
        Constant* chars = ConstantDataArray::getString(Context, text, true);
        auto* charsGV = new GlobalVariable(*TheModule, chars->getType(), true,
                                           GlobalValue::PrivateLinkage, chars, ".strlit.chars");
        charsGV->setUnnamedAddr(GlobalValue::UnnamedAddr::Global);
        Constant* zero = ConstantInt::get(Type::getInt32Ty(Context), 0);
        Constant* bufPtr = ConstantExpr::getInBoundsGetElementPtr(
            chars->getType(), charsGV, ArrayRef<Constant*>{zero, zero});
        Constant* init = ConstantStruct::get(strTy, {
            ConstantExpr::getBitCast(bufPtr, strTy->getElementType(0)),
            ConstantInt::get(strTy->getElementType(1), len)});
        // Preceded by an object header like every runtime value (see
        // QuirkHeader): { {magic, QT_STRING}, String }, and the literal is
        // the address of the String part. Writable (not `constant`):
        // nothing should write it, but a stray write must not fault.
        Type* i32 = Type::getInt32Ty(Context);
        StructType* hdrTy = StructType::get(Context, {i32, i32});
        StructType* boxTy = StructType::get(Context, {hdrTy, strTy});
        Constant* hdr = ConstantStruct::get(hdrTy, {
            ConstantInt::get(i32, 0x4B525551u), ConstantInt::get(i32, structGen->objectTypeId("String"))});
        auto* gv = new GlobalVariable(*TheModule, boxTy, false,
                                      GlobalValue::PrivateLinkage, ConstantStruct::get(boxTy, {hdr, init}),
                                      ".strlit");
        // 16: keeps the String part at an address ≡ 8 (mod 16), like
        // quirk_alloc'd objects — quirk_type_of relies on that.
        gv->setAlignment(Align(16));
        Constant* strPtr = ConstantExpr::getInBoundsGetElementPtr(boxTy, gv,
            ArrayRef<Constant*>{ConstantInt::get(i32, 0), ConstantInt::get(i32, 1)});
        stringConstants[text] = strPtr;
        return strPtr;
    }

    // A value arriving untyped (List/Map element, Any param) at a slot
    // annotated with a *plain* generic (`b: Box`) must really be the
    // uniform `Box` — a specialization (`Box[Int]`) has a different
    // field layout. Switch on __type_id and throw a TypeError naming the
    // right annotation instead of reading fields at the wrong offsets.
    Value* emitGenericGuard(Value* structPtr, const std::string& sName) {
        auto it = genericSpecs.find(sName);
        if (it == genericSpecs.end() || !structPtr->getType()->isPointerTy()) return structPtr;
        std::vector<std::pair<int, std::string>> bad;
        for (const auto& spec : it->second) {
            int id = structGen->typeIdOf(spec);
            if (id > 0) bad.push_back({id, spec});
        }
        if (bad.empty() || structGen->typeIdOf(sName) <= 0) return structPtr;

        Function* fn = Builder.GetInsertBlock()->getParent();
        BasicBlock* checkBB = BasicBlock::Create(Context, "gguard_check", fn);
        BasicBlock* okBB    = BasicBlock::Create(Context, "gguard_ok", fn);
        Value* isNull = Builder.CreateIsNull(structPtr, "gguard_null");
        Builder.CreateCondBr(isNull, okBB, checkBB);

        Builder.SetInsertPoint(checkBB);
        Value* tidPtr = Builder.CreateBitCast(structPtr, PointerType::getUnqual(Type::getInt32Ty(Context)));
        Value* tid = Builder.CreateLoad(Type::getInt32Ty(Context), tidPtr, "gguard_tid");
        SwitchInst* sw = Builder.CreateSwitch(tid, okBB, (unsigned)bad.size());
        FunctionCallee thrower = TheModule->getOrInsertFunction("quirk_throw_exception",
            FunctionType::get(Type::getVoidTy(Context),
                              {Type::getInt8PtrTy(Context), Type::getInt8PtrTy(Context)}, false));
        for (const auto& [id, spec] : bad) {
            BasicBlock* failBB = BasicBlock::Create(Context, "gguard_fail", fn);
            sw->addCase(ConstantInt::get(Type::getInt32Ty(Context), id), failBB);
            Builder.SetInsertPoint(failBB);
            auto dn = builtinGen->displayNames.find(spec);
            std::string shown = dn != builtinGen->displayNames.end() ? dn->second : spec;
            std::string msg = "expected " + sName + " (untyped generic) but got " + shown +
                              "; annotate the binding as " + shown;
            Builder.CreateCall(thrower, {Builder.CreateGlobalStringPtr("TypeError"),
                                         Builder.CreateGlobalStringPtr(msg)});
            Builder.CreateBr(okBB);
        }
        Builder.SetInsertPoint(okBB);
        return structPtr;
    }

    // Emit unboxing from Any* to a specific LLVM target type.
    //
    // For Int/Double targets we route through the runtime's
    // quirk_opaque_to_int / quirk_opaque_to_double helpers, which
    // accept any of the three opaque shapes (tagged int, Any* heap
    // wrap, raw value cast) safely. The old code called
    // Core_Primitives_Any_to_int which assumed a real Any*; passing a
    // tagged-int (the common shape returned by list[i] for an Int
    // element) made it dereference a small-int address and SIGSEGV.
    Value* emitUnboxToType(Value* anyPtr, Type* targetType) {
        Type* i8p = Type::getInt8PtrTy(Context);
        Value* asI8 = anyPtr;
        if (anyPtr->getType() != i8p)
            asI8 = Builder.CreateBitCast(anyPtr, i8p);

        if (targetType->isIntegerTy(64) || targetType->isIntegerTy(32)) {
            Value* n = quirk::decodeUntypedInt(Context, TheModule.get(), Builder, asI8);
            return targetType->isIntegerTy(64) ? n : Builder.CreateTrunc(n, targetType);
        }
        if (targetType->isDoubleTy()) {
            FunctionCallee f = TheModule->getOrInsertFunction(
                "quirk_opaque_to_double",
                FunctionType::get(Type::getDoubleTy(Context), {i8p}, false));
            return Builder.CreateCall(f, {asI8});
        }
        // Fall-through path uses the original Any*-based logic for
        // struct-pointer targets.
        if (anyPtr->getType()->isPointerTy() &&
            anyPtr->getType()->getPointerElementType()->isIntegerTy(8) &&
            StructTypes.count("Any")) {
            anyPtr = Builder.CreateBitCast(anyPtr, PointerType::getUnqual(StructTypes["Any"]));
        }
        if (targetType->isPointerTy() && targetType->getPointerElementType()->isStructTy()) {
            std::string name = cast<StructType>(targetType->getPointerElementType())->getName().str();
            if (name.find("struct.") == 0) name = name.substr(7);
            if (name.find("String") != std::string::npos) {
                // quirk_opaque_to_string already handles the three
                // shapes we might see at this point — tagged-int Any
                // (stringifies to "N"), heap Any* (dispatches via
                // tag), or raw String* (passes through). The
                // previously-used `Any_to_str` only handled the
                // tagged-Any case; raw String* cast to Any* read
                // garbage from the tag slot. `_or_null` keeps a null
                // Any (Map.get miss) null rather than the string "null".
                FunctionCallee f = TheModule->getOrInsertFunction(
                    "quirk_opaque_to_string_or_null",
                    FunctionType::get(targetType,
                                      {Type::getInt8PtrTy(Context)}, false));
                Value* asI8 = anyPtr;
                if (anyPtr->getType() != Type::getInt8PtrTy(Context))
                    asI8 = Builder.CreateBitCast(anyPtr, Type::getInt8PtrTy(Context));
                return Builder.CreateCall(f, {asI8});
            }
            // For Tuple targets specifically, route through
            // `quirk_opaque_to_struct` — Tuples are the one type
            // we now Any-box at store time (v3.25.0), so the
            // value at read time might be Any-wrapped or raw, and
            // the helper sniffs which it is and unwraps as needed.
            //
            // We deliberately do NOT extend this dispatch to other
            // struct types. The helper's heuristic — "is the first
            // 4 bytes a valid Any tag (0..10)?" — collides with
            // user structs whose first field happens to be a small
            // int or enum variant. e.g. a `Token { kind: TokenKind
            // = 0..50; ... }` would be misread as an Any-tagged
            // box, return its `value` field as the "raw ptr", and
            // corrupt every subsequent access. The bitcast below
            // is safe for the raw struct-pointer shape every
            // non-Tuple struct type takes today.
            bool isTuple = (name == "Tuple" || name.rfind("Tuple.", 0) == 0);
            if (isTuple) {
                FunctionCallee f = TheModule->getOrInsertFunction(
                    "quirk_opaque_to_struct",
                    FunctionType::get(Type::getInt8PtrTy(Context),
                                      {Type::getInt8PtrTy(Context)}, false));
                Value* asI8 = anyPtr;
                if (anyPtr->getType() != Type::getInt8PtrTy(Context))
                    asI8 = Builder.CreateBitCast(anyPtr, Type::getInt8PtrTy(Context));
                Value* raw = Builder.CreateCall(f, {asI8});
                return Builder.CreateBitCast(raw, targetType);
            }
            // Any other struct (a Callable too): an Any box — by its header,
            // no guessing from the first bytes — gives what it holds
            // (`h: Holder = x` with `x: Any = Holder()`); a raw pointer
            // passes through. The bitcast alone read the box as the struct.
            {
                Type* i8p = Type::getInt8PtrTy(Context);
                Value* asI8 = anyPtr->getType() == i8p ? anyPtr : Builder.CreateBitCast(anyPtr, i8p);
                const char* helper = name == "Callable" ? "quirk_unwrap_callable" : "quirk_unwrap_any_obj";
                Value* raw = Builder.CreateCall(TheModule->getOrInsertFunction(helper, i8p, i8p), {asI8}, "unboxed");
                anyPtr = raw;
            }
            return emitGenericGuard(Builder.CreateBitCast(anyPtr, targetType), name);
        }
        return Builder.CreateBitCast(anyPtr, targetType);
    }

    void handleWhile(WhileNode* node, Function* parentFunc) {
        if (verbose) std::cerr << "[Codegen]     handleWhile\n";
        flowGen->generateWhile(node, parentFunc,
            [this](Node* n) -> Value* {
                Value* cond = this->handleExpression(n);
                if (!cond) {
                    if (verbose) std::cerr << "[Codegen] WARNING: while-condition evaluated to nullptr, defaulting to false\n";
                    return ConstantInt::getFalse(Context);
                }
                return cond;
            },
            [this, parentFunc](Node* n) { this->handleStatement(n, parentFunc); });
    }

    // --- List Comprehension: [expr for var in iterable (where cond)] ---
    Value* generateListComprehension(ListComprehensionNode* comp) {
        Function* parentFunc = Builder.GetInsertBlock()->getParent();

        // 1. Create an empty result list.
        std::vector<Value*> noArgs;
        Value* resultList = structGen->allocateAndInit("List", noArgs);
        if (!resultList) return nullptr;

        Function* appendFunc = TheModule->getFunction("Core_Collections_List_List_append");
        if (!appendFunc) return resultList;

        // 2. Evaluate the iterable and get its iterator.
        Value* iterable = handleExpression(comp->iterable.get());
        if (!iterable) return resultList;
        if (iterable->getType()->isPointerTy() &&
            iterable->getType()->getPointerElementType()->isPointerTy())
            iterable = Builder.CreateLoad(iterable->getType()->getPointerElementType(), iterable);

        if (!iterable->getType()->isPointerTy() ||
            !iterable->getType()->getPointerElementType()->isStructTy())
            return resultList;

        StructType* st = cast<StructType>(iterable->getType()->getPointerElementType());
        std::string structName = st->getName().str();

        auto resolveF = [&](const std::string& n) -> Function* {
            Function* f = TheModule->getFunction(n);
            if (!f && functionDeclarations.count(n)) {
                const auto& ln = functionDeclarations[n]->linkageName;
                if (!ln.empty()) f = TheModule->getFunction(ln);
            }
            return f;
        };

        bool isPair = !comp->varName2.empty();
        Function* iterFunc = isPair ? resolveF(structName + "___iter_pairs") : nullptr;
        if (!iterFunc) iterFunc = resolveF(structName + "___iter");
        if (!iterFunc) iterFunc = resolveF(structName + "__iter");
        if (!iterFunc) return resultList;

        Value* iteratorObj = Builder.CreateCall(iterFunc, {iterable}, "comp_iter");
        StructType* iterST = cast<StructType>(iteratorObj->getType()->getPointerElementType());
        std::string iterName = iterST->getName().str();

        Function* hasNextFunc = resolveF(iterName + "___has_next");
        if (!hasNextFunc) hasNextFunc = resolveF(iterName + "__has_next");
        Function* nextFunc = resolveF(iterName + "___next");
        if (!nextFunc) nextFunc = resolveF(iterName + "__next");
        Function* curValFunc = isPair ? resolveF(iterName + "___current_value") : nullptr;
        if (!hasNextFunc || !nextFunc) return resultList;

        // 3. Loop: cond → body → back
        BasicBlock* condBB  = BasicBlock::Create(Context, "lcomp_cond",  parentFunc);
        BasicBlock* bodyBB  = BasicBlock::Create(Context, "lcomp_body",  parentFunc);
        BasicBlock* afterBB = BasicBlock::Create(Context, "lcomp_after", parentFunc);

        Builder.CreateBr(condBB);
        Builder.SetInsertPoint(condBB);
        Value* hasNext = Builder.CreateCall(hasNextFunc, {iteratorObj});
        Builder.CreateCondBr(flowGen->toBool(hasNext), bodyBB, afterBB);

        Builder.SetInsertPoint(bodyBB);
        Value* item = Builder.CreateCall(nextFunc, {iteratorObj}, "comp_item");
        varGen->defineLocalVariable(comp->varName, item);
        if (isPair && curValFunc) {
            Value* val = Builder.CreateCall(curValFunc, {iteratorObj}, "comp_val");
            varGen->defineLocalVariable(comp->varName2, val);
        }

        // 4. Optional where filter.
        if (comp->condition) {
            BasicBlock* appendBB = BasicBlock::Create(Context, "lcomp_append", parentFunc);
            Value* cond = handleExpression(comp->condition.get());
            Builder.CreateCondBr(flowGen->toBool(cond), appendBB, condBB);
            Builder.SetInsertPoint(appendBB);
        }

        // 5. Evaluate element and append.
        Value* elem = handleExpression(comp->expr.get());
        if (elem) {
            Type* voidPtr = Type::getInt8PtrTy(Context);
            Value* boxed = elem;
            if (elem->getType()->isIntegerTy()) boxed = encodeUntypedInt(elem, voidPtr);
            else if (elem->getType() != voidPtr) boxed = Builder.CreateBitCast(elem, voidPtr);
            Builder.CreateCall(appendFunc, {resultList, boxed});
        }
        Builder.CreateBr(condBB);
        Builder.SetInsertPoint(afterBB);
        return resultList;
    }

    // --- Map Comprehension: {key: val for var in iterable (where cond)} ---
    Value* generateMapComprehension(MapComprehensionNode* comp) {
        Function* parentFunc = Builder.GetInsertBlock()->getParent();

        // 1. Create empty map.
        std::vector<Value*> noArgs;
        Value* resultMap = structGen->allocateAndInit("Map", noArgs);
        if (!resultMap) return nullptr;

        Function* putFunc = TheModule->getFunction("Core_Collections_Map_Map_put");
        if (!putFunc) return resultMap;

        // 2. Evaluate iterable and get iterator.
        Value* iterable = handleExpression(comp->iterable.get());
        if (!iterable) return resultMap;
        if (iterable->getType()->isPointerTy() &&
            iterable->getType()->getPointerElementType()->isPointerTy())
            iterable = Builder.CreateLoad(iterable->getType()->getPointerElementType(), iterable);

        if (!iterable->getType()->isPointerTy() ||
            !iterable->getType()->getPointerElementType()->isStructTy())
            return resultMap;

        StructType* st = cast<StructType>(iterable->getType()->getPointerElementType());
        std::string structName = st->getName().str();

        auto resolveF = [&](const std::string& n) -> Function* {
            Function* f = TheModule->getFunction(n);
            if (!f && functionDeclarations.count(n)) {
                const auto& ln = functionDeclarations[n]->linkageName;
                if (!ln.empty()) f = TheModule->getFunction(ln);
            }
            return f;
        };

        bool isPair = !comp->varName2.empty();
        Function* iterFunc = isPair ? resolveF(structName + "___iter_pairs") : nullptr;
        if (!iterFunc) iterFunc = resolveF(structName + "___iter");
        if (!iterFunc) iterFunc = resolveF(structName + "__iter");
        if (!iterFunc) return resultMap;

        Value* iteratorObj = Builder.CreateCall(iterFunc, {iterable}, "mcomp_iter");
        StructType* iterST = cast<StructType>(iteratorObj->getType()->getPointerElementType());
        std::string iterName = iterST->getName().str();

        Function* hasNextFunc = resolveF(iterName + "___has_next");
        if (!hasNextFunc) hasNextFunc = resolveF(iterName + "__has_next");
        Function* nextFunc = resolveF(iterName + "___next");
        if (!nextFunc) nextFunc = resolveF(iterName + "__next");
        Function* curValFunc = isPair ? resolveF(iterName + "___current_value") : nullptr;
        if (!hasNextFunc || !nextFunc) return resultMap;

        BasicBlock* condBB  = BasicBlock::Create(Context, "mcomp_cond",  parentFunc);
        BasicBlock* bodyBB  = BasicBlock::Create(Context, "mcomp_body",  parentFunc);
        BasicBlock* afterBB = BasicBlock::Create(Context, "mcomp_after", parentFunc);

        Builder.CreateBr(condBB);
        Builder.SetInsertPoint(condBB);
        Value* hasNext = Builder.CreateCall(hasNextFunc, {iteratorObj});
        Builder.CreateCondBr(flowGen->toBool(hasNext), bodyBB, afterBB);

        Builder.SetInsertPoint(bodyBB);
        Value* item = Builder.CreateCall(nextFunc, {iteratorObj}, "mcomp_item");
        varGen->defineLocalVariable(comp->varName, item);
        if (isPair && curValFunc) {
            Value* val = Builder.CreateCall(curValFunc, {iteratorObj}, "mcomp_val");
            varGen->defineLocalVariable(comp->varName2, val);
        }

        if (comp->condition) {
            BasicBlock* putBB = BasicBlock::Create(Context, "mcomp_put", parentFunc);
            Value* cond = handleExpression(comp->condition.get());
            Builder.CreateCondBr(flowGen->toBool(cond), putBB, condBB);
            Builder.SetInsertPoint(putBB);
        }

        Value* keyVal = handleExpression(comp->keyExpr.get());
        Value* valVal = handleExpression(comp->valExpr.get());
        if (keyVal && valVal) {
            // Key must be a String* — unbox via quirk_opaque_to_string if it arrives as i8*
            if (keyVal->getType()->isPointerTy() &&
                keyVal->getType()->getPointerElementType()->isIntegerTy(8)) {
                Function* opaqueToStr = TheModule->getFunction("quirk_opaque_to_string");
                if (!opaqueToStr) {
                    Type* retTy = StructTypes.count("String")
                        ? (Type*)PointerType::getUnqual(StructTypes["String"])
                        : (Type*)Type::getInt8PtrTy(Context);
                    FunctionType* ft = FunctionType::get(retTy, {Type::getInt8PtrTy(Context)}, false);
                    opaqueToStr = Function::Create(ft, Function::ExternalLinkage, "quirk_opaque_to_string", TheModule.get());
                }
                keyVal = Builder.CreateCall(opaqueToStr, {keyVal}, "mcomp_key_str");
            }
            Builder.CreateCall(putFunc, {resultMap, keyVal, structGen->toUntypedValue(valVal)});
        }
        Builder.CreateBr(condBB);
        Builder.SetInsertPoint(afterBB);
        return resultMap;
    }

    Value* handleConstructor(ConstructorNode* node) {
        if (verbose) std::cerr << "[Codegen]     handleConstructor\n";
        return structGen->generateConstructor(node, [this](Node* n) { return this->handleExpression(n); });
    }

    void handleWith(WithNode* node, Function* parentFunc) {
        if (verbose) std::cerr << "[Codegen]     handleWith: var = " << node->varName << "\n";
        Value* resource = handleExpression(node->resource.get());
        if (!resource) return;

        StructType* st = cast<StructType>(resource->getType()->getPointerElementType());
        std::string typeName = st->getName().str();

        if (typeName.find("struct.") == 0) typeName = typeName.substr(7);

        std::string enterName = typeName + "___enter";
        Function* enterFunc = TheModule->getFunction(enterName);
        
        if (!enterFunc) {
            std::cerr << "[Codegen Error] Missing " << enterName << " in LLVM Module." << std::endl;
            return;
        }

        Value* contextVal = Builder.CreateCall(enterFunc, {resource});

        if (!node->varName.empty()) varGen->defineLocalVariable(node->varName, contextVal);

        std::string exitName = typeName + "___exit";
        Function* exitFunc = TheModule->getFunction(exitName);
        if (!exitFunc) {
            for (const auto& stmt : node->body) handleStatement(stmt.get(), parentFunc);
            return;
        }

        // The body runs under a handler, as a try's does: an exception in
        // it runs __exit (given the exception, if __exit takes one), then
        // goes on to whoever catches it. A return / break / continue runs
        // __exit on its way out (emitTryExits); falling off the end, below.
        parentFunc->removeFnAttr(Attribute::AlwaysInline);       // setjmp: see generateTryCatch
        parentFunc->addFnAttr(Attribute::NoInline);
        parentFunc->addFnAttr(Attribute::OptimizeNone);
        BasicBlock* bodyBB  = BasicBlock::Create(Context, "with_body",  parentFunc);
        BasicBlock* errorBB = BasicBlock::Create(Context, "with_error", parentFunc);
        BasicBlock* endBB   = BasicBlock::Create(Context, "with_end",   parentFunc);
        Value* jmpBuf = Builder.CreateCall(TheModule->getFunction("quirk_get_jmp_buf"));
#ifdef _WIN32
        Value* sj = Builder.CreateCall(TheModule->getFunction("_setjmp"),
            {jmpBuf, ConstantPointerNull::get(Type::getInt8PtrTy(Context))});
#else
        Value* sj = Builder.CreateCall(TheModule->getFunction("_setjmp"), {jmpBuf});
#endif
        Builder.CreateCondBr(Builder.CreateICmpNE(sj, ConstantInt::get(Type::getInt32Ty(Context), 0)), errorBB, bodyBB);

        Builder.SetInsertPoint(bodyBB);
        flowGen->pushWith(exitFunc, resource);
        for (const auto& stmt : node->body) handleStatement(stmt.get(), parentFunc);
        flowGen->popWith();
        if (!Builder.GetInsertBlock()->getTerminator()) {
            Builder.CreateCall(TheModule->getFunction("quirk_pop_try"));
            flowGen->emitWithExit(exitFunc, resource, nullptr);
            Builder.CreateBr(endBB);
        }

        Builder.SetInsertPoint(errorBB);                          // the throw popped the handler
        Value* exc = Builder.CreateCall(TheModule->getFunction("quirk_get_exception"));
        flowGen->emitWithExit(exitFunc, resource, exc);
        flowGen->emitRethrow(parentFunc, StructTypes);

        Builder.SetInsertPoint(endBB);
    }
};

Value* LLVMCodegen::handleExpression(Node* node) {
    if (auto call   = dynamic_cast<CallNode*>(node))   return handleCall(call);
    if (auto lambda = dynamic_cast<LambdaNode*>(node)) return handleLambda(lambda);

    if (auto lit = dynamic_cast<LiteralNode*>(node)) {
        if (lit->value == "true")  return ConstantInt::getTrue(Context);
        if (lit->value == "false") return ConstantInt::getFalse(Context);
        if (lit->value == "null")  return Constant::getNullValue(Type::getInt8PtrTy(Context));

        if (lit->value == "super") {
            Value* selfVal = varGen->resolveVariable("self");
            if (!selfVal || structHierarchy[currentCodegenClass].empty()) return nullptr;
            std::string parentName = structHierarchy[currentCodegenClass][0];
            return Builder.CreateBitCast(selfVal, PointerType::getUnqual(StructTypes[parentName]));
        }

        if (std::isdigit(lit->value[0])) {
            if (lit->value.find('.') != std::string::npos) return ConstantFP::get(Context, APFloat(std::stod(lit->value)));
            // Sema rejects literals outside Int's range (Q0208).
            return ConstantInt::get(Type::getInt64Ty(Context), (uint64_t)std::strtoll(lit->value.c_str(), nullptr, 10), /*isSigned=*/true);
        }
        
        if (lit->value.size() >= 2 && lit->value.front() == '"') {
            std::string rawStr = unescapeString(lit->value.substr(1, lit->value.size() - 2));
            return emitStringConstant(rawStr);
        }

        if (lit->value.size() >= 2 && lit->value.front() == '\'') {
            // Single-quoted literals are 1-char Strings (Char type is gone).
            std::string rawStr = unescapeString(lit->value.substr(1, lit->value.size() - 2));
            return emitStringConstant(rawStr);
        }

        if (varGen->exists(lit->value)) return varGen->resolveVariable(lit->value);

        // Function name in a value context (not a direct call) — synthesize
        // a Callable wrapper on the fly. Lets users pass `define`d functions
        // as Callable args, store them in variables, return them, etc.
        if (functionDeclarations.count(lit->value)) {
            if (Value* cb = emitFunctionAsCallable(lit->value)) return cb;
        }
        // Struct name in a value context: a Callable that constructs one.
        if (StructTypes.count(lit->value) && constructibleStructs.count(lit->value)) {
            if (Value* cb = emitThunkAsCallable(getOrCreateConstructorThunk(lit->value))) return cb;
        }
    }

    if (auto arr = dynamic_cast<ListLiteralNode*>(node)) return structGen->generateListLiteral(arr, [this](Node* n) { return this->handleExpression(n); });
    if (auto setLit = dynamic_cast<SetLiteralNode*>(node)) return structGen->generateSetLiteral(setLit, [this](Node* n) { return this->handleExpression(n); });
    if (auto mapLit = dynamic_cast<MapLiteralNode*>(node)) return structGen->generateMapLiteral(mapLit, [this](Node* n) { return this->handleExpression(n); });
    if (auto comp = dynamic_cast<ListComprehensionNode*>(node)) return generateListComprehension(comp);
    if (auto comp = dynamic_cast<MapComprehensionNode*>(node)) return generateMapComprehension(comp);
    if (auto tup = dynamic_cast<TupleLiteralNode*>(node)) return structGen->generateTupleLiteral(tup,
        [this](Node* n) { return this->handleExpression(n); },
        [this](Value* v) { return this->boxToVoidPtr(v); });

    // RangeLiteralNode in non-for-loop expression context is not supported directly
    if (dynamic_cast<RangeLiteralNode*>(node)) return nullptr;

    if (auto binOp = dynamic_cast<BinaryOpNode*>(node);
        binOp && binOp->op == "[]" && !binOp->elemType.empty() && StructTypes.count(binOp->elemType)) {
        // `xs[i]` on a List[S]: Sema proved the element is an S.
        std::string et = std::move(binOp->elemType);
        Value* v = handleExpression(node);
        binOp->elemType = et;
        if (v && v->getType() == Type::getInt8PtrTy(Context))
            v = Builder.CreateBitCast(v, PointerType::getUnqual(StructTypes[et]), "elem");
        return v;
    }
    if (auto binOp = dynamic_cast<BinaryOpNode*>(node)) {
        if (binOp->op == "not") return mathGen->generateNot(handleExpression(binOp->left.get()));
        if (binOp->op == "~") {
            Value* v = handleExpression(binOp->left.get());
            if (!v) return nullptr;
            // A struct with `__invert__`: call it.
            if (v->getType()->isPointerTy() && v->getType()->getPointerElementType()->isStructTy()) {
                std::string sName = cast<StructType>(v->getType()->getPointerElementType())->getName().str();
                if (sName.find("struct.") == 0) sName = sName.substr(7);
                Function* fn = nullptr;
                auto sIt = structMethodNodes.find(sName);
                if (sIt != structMethodNodes.end()) {
                    auto mIt = sIt->second.find("__invert");
                    if (mIt != sIt->second.end() && !mIt->second->linkageName.empty())
                        fn = TheModule->getFunction(mIt->second->linkageName);
                }
                if (!fn) fn = TheModule->getFunction(sName + "___invert");
                if (fn && fn->arg_size() >= 1) {
                    Value* self = v;
                    Type* want = fn->getFunctionType()->getParamType(0);
                    if (self->getType() != want) self = Builder.CreateBitCast(self, want);
                    return Builder.CreateCall(fn, {self}, "invert_result");
                }
            }
            return mathGen->generateBitNot(v);
        }

        // Postfix `?` — null/zero check: true when value is not null/zero
        if (binOp->op == "?") {
            Value* val = handleExpression(binOp->left.get());
            if (!val) return ConstantInt::getFalse(Context);
            if (val->getType()->isPointerTy())
                return Builder.CreateICmpNE(val, Constant::getNullValue(val->getType()), "hasval");
            if (val->getType()->isIntegerTy())
                return Builder.CreateICmpNE(val, ConstantInt::get(val->getType(), 0), "hasval");
            if (val->getType()->isDoubleTy())
                return Builder.CreateFCmpONE(val, ConstantFP::get(val->getType(), 0.0), "hasval");
            return ConstantInt::getTrue(Context);
        }
        if (binOp->op == "and" || binOp->op == "or") return mathGen->generateLogicOp(binOp->op, handleExpression(binOp->left.get()), binOp->right.get(), [this](Node* n) { return this->handleExpression(n); });

        // ── `val is TypeName` ─────────────────────────────────────────────────
        // RHS is always a LiteralNode whose value is the bare type name string.
        // Emits: Core_Primitives_Any_isinstance(val_as_i8*, type_name_String*)
        if (binOp->op == "is") {
            Value* lval = handleExpression(binOp->left.get());
            if (!lval) return ConstantInt::getFalse(Context);

            std::string typeName;
            if (auto* lit = dynamic_cast<LiteralNode*>(binOp->right.get()))
                typeName = lit->value;
            // A name two modules define (`Item_in_shapes`): the runtime knows
            // it as written (`Item`: quirk_register_type's).
            std::string internal = typeName;
            if (quirk::typeDisplayNames().count(typeName))
                typeName = quirk::withoutModule(quirk::typeDisplayNames()[typeName]);

            // Build a null-terminated C string constant for the type name
            Constant* typeNameCStr = Builder.CreateGlobalStringPtr(typeName, "type_name_cstr");

            // Get or declare make_String
            Function* makeStrFn = TheModule->getFunction("make_String");
            if (!makeStrFn) {
                // Declare as (i8*) -> i8* (opaque pointer to String)
                FunctionType* ft = FunctionType::get(
                    Type::getInt8PtrTy(Context), {Type::getInt8PtrTy(Context)}, false);
                makeStrFn = Function::Create(ft, Function::ExternalLinkage, "make_String", TheModule.get());
            }
            Value* typeStrVal = Builder.CreateCall(makeStrFn, {typeNameCStr}, "type_str");

            // Cast lval to i8* for isinstance — use the canonical boxer so
            // doubles get the proper bitcast→i64→inttoptr sequence; raw
            // IntToPtr would emit invalid IR for a double `lval` (e.g.,
            // `3.14 is Double`).
            Value* lvalI8 = boxToVoidPtr(lval);

            // Get or declare Core_Primitives_Any_isinstance(i8*, i8*) -> i32
            Function* isinstanceFn = TheModule->getFunction("Core_Primitives_Quirk_isinstance");
            if (!isinstanceFn) {
                FunctionType* ft = FunctionType::get(
                    Type::getInt32Ty(Context),
                    {Type::getInt8PtrTy(Context), Type::getInt8PtrTy(Context)}, false);
                isinstanceFn = Function::Create(ft, Function::ExternalLinkage, "Core_Primitives_Quirk_isinstance", TheModule.get());
            }
            Value* result = nullptr;
            // A user struct (`x is Shape`; a subclass too): by its type id
            // (`internal`: the literal as written, a colliding name rewritten).
            if (!internal.empty() && structGen->typeIds().count(internal) && StructTypes.count(internal)) {
                FunctionCallee isStructFn = TheModule->getOrInsertFunction("quirk_is_struct",
                    FunctionType::get(Type::getInt32Ty(Context),
                                      {Type::getInt8PtrTy(Context), Type::getInt32Ty(Context), Type::getInt8PtrTy(Context)}, false));
                result = Builder.CreateCall(isStructFn, {lvalI8,
                    ConstantInt::get(Type::getInt32Ty(Context), structGen->objectTypeId(internal)), typeStrVal}, "is_struct");
            } else {
                result = Builder.CreateCall(isinstanceFn, {lvalI8, typeStrVal}, "isinstance_result");
            }
            return Builder.CreateICmpNE(result, ConstantInt::get(Type::getInt32Ty(Context), 0), "is_bool");
        }
        // ── end `is` ─────────────────────────────────────────────────────────

        // ── `elem in collection` ─────────────────────────────────────────────
        if (binOp->op == "in" || binOp->op == "not in") {
            Value* elem = handleExpression(binOp->left.get());
            Value* coll = handleExpression(binOp->right.get());
            if (!elem || !coll) return ConstantInt::getFalse(Context);

            Type* i8PtrTy = Type::getInt8PtrTy(Context);
            Value* elemI8 = elem->getType() == i8PtrTy
                ? elem
                : (elem->getType()->isPointerTy()
                    ? Builder.CreateBitCast(elem, i8PtrTy)
                    : encodeUntypedInt(elem, i8PtrTy));

            Value* result = nullptr;

            // Determine collection type and dispatch accordingly
            bool isMap = false, isSet = false, isString = false;
            if (coll->getType()->isPointerTy() && coll->getType()->getPointerElementType()->isStructTy()) {
                std::string sname = cast<StructType>(coll->getType()->getPointerElementType())->getName().str();
                if (sname.find("Set") != std::string::npos) isSet = true;
                else if (sname.find("Map") != std::string::npos) isMap = true;
            } else if (coll->getType()->isPointerTy() && coll->getType()->getPointerElementType()->isIntegerTy(8)) {
                isString = true;
            }

            bool isBytes = StructTypes.count("Bytes") &&
                coll->getType() == PointerType::getUnqual(StructTypes["Bytes"]);
            if (isBytes) {
                // `byte in b` / `run in b` → Bytes.contains(b, elem_i8)
                FunctionCallee cFn = TheModule->getOrInsertFunction("Core_Collections_Bytes_Bytes_contains",
                    Type::getInt32Ty(Context), coll->getType(), i8PtrTy);
                result = Builder.CreateCall(cFn, {coll, elemI8}, "in_result");
            } else if (isSet) {
                // `elem in set` → Set.has(set, elem_i8)
                Function* hasFn = TheModule->getFunction("Core_Collections_Set_Set_has");
                if (!hasFn) {
                    FunctionType* ft = FunctionType::get(Type::getInt32Ty(Context), {coll->getType(), i8PtrTy}, false);
                    hasFn = Function::Create(ft, Function::ExternalLinkage, "Core_Collections_Set_Set_has", TheModule.get());
                }
                result = Builder.CreateCall(hasFn, {coll, elemI8}, "in_result");
            } else if (isMap) {
                // `key in map` → Map.has(map, key_str)
                // elem should be a String*; if it's i8* wrap it
                Value* keyStr = elem;
                if (StructTypes.count("String")) {
                    Type* strPtrTy = PointerType::getUnqual(StructTypes["String"]);
                    if (elem->getType() != strPtrTy) {
                        Function* opaqueToStr = TheModule->getFunction("quirk_opaque_to_string");
                        if (!opaqueToStr) {
                            FunctionType* ft = FunctionType::get(strPtrTy, {i8PtrTy}, false);
                            opaqueToStr = Function::Create(ft, Function::ExternalLinkage, "quirk_opaque_to_string", TheModule.get());
                        }
                        Value* asI8 = elem->getType() == i8PtrTy ? elem : Builder.CreateBitCast(elem, i8PtrTy);
                        keyStr = Builder.CreateCall(opaqueToStr, {asI8}, "key_str");
                    }
                }
                Function* hasFn = TheModule->getFunction("Core_Collections_Map_Map_has");
                if (!hasFn) {
                    Type* mapPtrTy = coll->getType();
                    Type* strPtrTy = StructTypes.count("String") ? (Type*)PointerType::getUnqual(StructTypes["String"]) : i8PtrTy;
                    FunctionType* ft = FunctionType::get(Type::getInt32Ty(Context), {mapPtrTy, strPtrTy}, false);
                    hasFn = Function::Create(ft, Function::ExternalLinkage, "Core_Collections_Map_Map_has", TheModule.get());
                }
                result = Builder.CreateCall(hasFn, {coll, keyStr}, "in_result");
            } else if (isString) {
                // `sub in str` → String.contains via strstr check
                // Build both as String* then call Core_String_String_contains
                Value* collStr = coll; // already i8* (char*)
                std::vector<Value*> args = {collStr};
                Value* strObj = structGen->allocateAndInit("String", args);
                Function* containsFn = TheModule->getFunction("Core_String_String_contains");
                if (!containsFn) {
                    Type* strPtrTy = PointerType::getUnqual(StructTypes["String"]);
                    FunctionType* ft = FunctionType::get(Type::getInt32Ty(Context), {strPtrTy, strPtrTy}, false);
                    containsFn = Function::Create(ft, Function::ExternalLinkage, "Core_String_String_contains", TheModule.get());
                }
                // elem must be a String* too
                Value* elemStr = elemI8;
                if (StructTypes.count("String")) {
                    std::vector<Value*> eargs = {elemI8};
                    elemStr = structGen->allocateAndInit("String", eargs);
                }
                result = Builder.CreateCall(containsFn, {strObj, elemStr}, "in_result");
            } else {
                // Default: List.contains
                Value* collI8 = coll->getType() == i8PtrTy ? coll : Builder.CreateBitCast(coll, i8PtrTy);
                Function* containsFn = TheModule->getFunction("Core_Collections_List_List_contains");
                if (!containsFn) {
                    FunctionType* ft = FunctionType::get(Type::getInt32Ty(Context), {i8PtrTy, i8PtrTy}, false);
                    containsFn = Function::Create(ft, Function::ExternalLinkage, "Core_Collections_List_List_contains", TheModule.get());
                }
                result = Builder.CreateCall(containsFn, {collI8, elemI8}, "in_result");
            }

            Value* boolResult = Builder.CreateICmpNE(result, ConstantInt::get(Type::getInt32Ty(Context), 0), "in_bool");
            if (binOp->op == "not in") boolResult = Builder.CreateNot(boolResult, "not_in_bool");
            return boolResult;
        }
        // ── end `in` / `not in` ──────────────────────────────────────────────

        // ── `expr as TypeName` ───────────────────────────────────────────────
        if (binOp->op == "as") {
            Value* src = handleExpression(binOp->left.get());
            if (!src) return nullptr;
            std::string targetType;
            if (auto* lit = dynamic_cast<LiteralNode*>(binOp->right.get()))
                targetType = lit->value;

            Type* srcTy = src->getType();
            Type* i32Ty = Type::getInt32Ty(Context);
            Type* intTy = Type::getInt64Ty(Context);   // Quirk Int
            Type* dblTy = Type::getDoubleTy(Context);

            if (targetType == "Double" || targetType == "Float") {
                if (srcTy->isIntegerTy())  return Builder.CreateSIToFP(src, dblTy, "cast_dbl");
                if (srcTy->isDoubleTy())   return src;
            }
            if (targetType == "Int" || targetType == "Int32") {
                Type* dst = targetType == "Int" ? intTy : i32Ty;
                if (srcTy->isDoubleTy())      return Builder.CreateFPToSI(src, dst, "cast_int");
                if (srcTy->isIntegerTy(1))    return Builder.CreateZExt(src, dst, "cast_int");
                if (srcTy->isIntegerTy(8))    return Builder.CreateZExt(src, dst, "cast_int");
                if (srcTy->isIntegerTy())     return Builder.CreateSExtOrTrunc(src, dst, "cast_int");
                if (srcTy->isPointerTy()) {
                    Value* n = quirk::decodeUntypedInt(Context, TheModule.get(), Builder, src);
                    return dst == intTy ? n : Builder.CreateTrunc(n, dst, "cast_int");
                }
            }
            if (targetType == "Bool") {
                if (srcTy->isIntegerTy(1))  return src;
                if (srcTy->isIntegerTy())   return Builder.CreateICmpNE(src, ConstantInt::get(srcTy, 0), "cast_bool");
                if (srcTy->isDoubleTy())    return Builder.CreateFCmpONE(src, ConstantFP::get(dblTy, 0.0), "cast_bool");
                if (srcTy->isPointerTy())   return Builder.CreateICmpNE(src, Constant::getNullValue(srcTy), "cast_bool");
            }
            if (targetType == "String") {
                // Int/Bool/Double → String via runtime str helpers
                if (srcTy->isIntegerTy(1)) {
                    Function* f = TheModule->getFunction("Core_Primitives_Bool_str");
                    if (f) {
                        Value* ext = Builder.CreateZExt(src, i32Ty);
                        return Builder.CreateCall(f, {ext}, "cast_str");
                    }
                }
                if (srcTy->isIntegerTy()) {
                    Value* n = Builder.CreateSExtOrTrunc(src, intTy);
                    Function* f = TheModule->getFunction("Core_Primitives_Int_str");
                    if (f) return Builder.CreateCall(f, {n}, "cast_str");
                }
                if (srcTy->isDoubleTy()) {
                    Function* f = TheModule->getFunction("Core_Primitives_Double_str");
                    if (f) return Builder.CreateCall(f, {src}, "cast_str");
                }
            }
            // Pointer-to-pointer: bitcast (covers Any, struct upcasts, etc.)
            if (srcTy->isPointerTy()) {
                Type* dstTy = typeGen->getLLVMType(targetType);
                if (dstTy && dstTy->isPointerTy())
                    return Builder.CreateBitCast(src, dstTy, "cast_ptr");
                // Any = i8*
                if (targetType == "Any")
                    return Builder.CreateBitCast(src, Type::getInt8PtrTy(Context), "cast_any");
            }
            return src; // no-op fallback
        }
        // ── end `as` ─────────────────────────────────────────────────────────

        Value* L = handleExpression(binOp->left.get());
        Value* R = handleExpression(binOp->right.get());
        if (!L || !R) return nullptr;

        // Normalize `expr == null` / `expr != null` for any pointer type.
        // `null` evaluates as a typeless `i8*` ConstantPointerNull; without
        // this fixup, the magic-method dispatch fails (no `Match___eq`) and
        // the math fallback ICmps mismatched pointer types.
        if (binOp->op == "==" || binOp->op == "!=") {
            auto isNullPtr = [](Value* v) {
                return isa<ConstantPointerNull>(v);
            };
            if (isNullPtr(R) && L->getType()->isPointerTy() && L->getType() != R->getType()) {
                R = ConstantPointerNull::get(cast<PointerType>(L->getType()));
            } else if (isNullPtr(L) && R->getType()->isPointerTy() && L->getType() != R->getType()) {
                L = ConstantPointerNull::get(cast<PointerType>(R->getType()));
            }
            // An untyped value (or an Any) is null when it's the null
            // pointer or a boxed null — what json.loads gives for `null`:
            // `m["a"] == null` was false for {"a": null} (`is Null` was true).
            if (isNullPtr(L) != isNullPtr(R)) {
                Value* other = isNullPtr(L) ? R : L;
                Type* ot = other->getType();
                bool untyped = ot->isPointerTy() && (ot->getPointerElementType()->isIntegerTy(8) ||
                    (ot->getPointerElementType()->isStructTy() &&
                     cast<StructType>(ot->getPointerElementType())->hasName() &&
                     cast<StructType>(ot->getPointerElementType())->getName() == "Any"));
                if (untyped) {
                    Type* i8p = Type::getInt8PtrTy(Context);
                    FunctionCallee nullish = TheModule->getOrInsertFunction("quirk_is_nullish",
                        FunctionType::get(Type::getInt32Ty(Context), {i8p}, false));
                    Value* r = Builder.CreateCall(nullish, {Builder.CreateBitCast(other, i8p)}, "is_nullish");
                    Value* zero = ConstantInt::get(Type::getInt32Ty(Context), 0);
                    return binOp->op == "==" ? Builder.CreateICmpNE(r, zero, "eq_null")
                                             : Builder.CreateICmpEQ(r, zero, "ne_null");
                }
            }
            // A number / Bool compared with null: from `x?.m()` / `x?.f`, it's
            // null when `x` was; anything else (an Int variable) never is.
            // (It was an ICmp of an i64 with a pointer: an LLVM assert.)
            if (isNullPtr(L) != isNullPtr(R)) {
                Value* other = isNullPtr(L) ? R : L;
                if (!other->getType()->isPointerTy()) {
                    auto it = safeNullFlags.find(other);
                    auto* flag = it != safeNullFlags.end() ? dyn_cast<Instruction>(it->second) : nullptr;
                    // (Only this function's: a value freed elsewhere could reuse the key.)
                    if (flag && flag->getFunction() == Builder.GetInsertBlock()->getParent())
                        return binOp->op == "==" ? flag : Builder.CreateNot(flag, "safe_not_null");
                    return ConstantInt::get(Type::getInt1Ty(Context), binOp->op == "!=" ? 1 : 0);
                }
            }
            // Both null-pointer comparisons now resolve via the math fallback
            // ICmpEQ/ICmpNE on matching pointer types.
            if (isNullPtr(L) || isNullPtr(R)) {
                if (binOp->op == "==")
                    return Builder.CreateICmpEQ(L, R, "ptr_eq_null");
                else
                    return Builder.CreateICmpNE(L, R, "ptr_ne_null");
            }

            // Boxed-Any compared to a primitive Bool/Int literal — e.g.
            // `pred(v) == false` where pred is a `Callable` returning Bool,
            // or `pairs.get(0).0 == 10` where the tuple data is a tagged
            // int (`IntToPtr(N)`). Two i8* encodings can show up:
            //   - Any* heap-box (tagged ANY_INT/BOOL/CHAR — from box_*)
            //   - Tagged integer (`inttoptr` of an i32 — from arithmetic
            //     and tuple/list storage of small ints)
            // `quirk_opaque_to_int` handles both transparently;
            // `Core_Primitives_Any_to_int` SEGV'd on tagged ints because
            // it derefs `.tag` on pointer N.
            Type* i8p = Type::getInt8PtrTy(Context);
            Type* intTy = Type::getInt64Ty(Context);
            // Equal only when the untyped side is a number of that value
            // (quirk_opaque_eq_int): a Map / String / List read as an Int
            // was 0, so `caps["x"] != false` was false for a Map there.
            if ((L->getType() == i8p && R->getType()->isIntegerTy()) ||
                (R->getType() == i8p && L->getType()->isIntegerTy())) {
                Value* p = L->getType() == i8p ? L : R;
                Value* n = L->getType() == i8p ? R : L;
                if (n->getType()->isIntegerTy(1))
                    n = Builder.CreateZExt(n, intTy, "bool_widen");
                else if (n->getType() != intTy)
                    n = Builder.CreateIntCast(n, intTy, true, "int_widen");
                if (isa<ConstantPointerNull>(p)) {
                    Value* eq = Builder.CreateICmpEQ(n, ConstantInt::get(intTy, 0), "null_eq_int");
                    return binOp->op == "!=" ? Builder.CreateNot(eq, "null_ne_int") : eq;
                }
                FunctionCallee eqInt = TheModule->getOrInsertFunction("quirk_opaque_eq_int",
                    FunctionType::get(Type::getInt32Ty(Context), {i8p, intTy}, false));
                Value* r = Builder.CreateCall(eqInt, {p, n}, "opaque_eq_int");
                Value* zero = ConstantInt::get(Type::getInt32Ty(Context), 0);
                return binOp->op == "!=" ? Builder.CreateICmpEQ(r, zero, "opaque_ne_int")
                                         : Builder.CreateICmpNE(r, zero, "opaque_eq_int_b");
            }
            // i8* (type-erased generic-field read) vs typed struct
            // pointer — the v3 phase 3-b substitution narrows
            // `w.value` to e.g. String at Sema time but the field
            // still lowers as i8*. Bitcast the i8* to the struct ptr
            // type so the magic `___eq` dispatch (below) finds the
            // method and the fallback ICmp uses matching ptr types.
            // For String specifically, dispatch routes through
            // Core_String_String___eq for value-based equality.
            if (L->getType() == i8p && R->getType()->isPointerTy() &&
                R->getType() != i8p &&
                R->getType()->getPointerElementType()->isStructTy()) {
                L = Builder.CreateBitCast(L, R->getType(), "lhs_struct_unbox");
            } else if (R->getType() == i8p && L->getType()->isPointerTy() &&
                       L->getType() != i8p &&
                       L->getType()->getPointerElementType()->isStructTy()) {
                R = Builder.CreateBitCast(R, L->getType(), "rhs_struct_unbox");
            }
            // Both sides erased — no struct type info either way.
            // Route through quirk_opaque_eq, which does shape-aware
            // equality (tagged-int / Any* / String). Without this,
            // `b1.equals(b2)` on `Box[String]` falls through to raw
            // pointer eq and two distinct heap allocations of the
            // same string compare false.
            else if (L->getType() == i8p && R->getType() == i8p) {
                FunctionCallee opEq = TheModule->getOrInsertFunction(
                    "quirk_opaque_eq", Type::getInt32Ty(Context), i8p, i8p);
                Value* res = Builder.CreateCall(opEq, {L, R}, "opaque_eq");
                Value* asBool = Builder.CreateICmpNE(res,
                    ConstantInt::get(Type::getInt32Ty(Context), 0), "opaque_eq_b");
                if (binOp->op == "!=")
                    asBool = Builder.CreateNot(asBool, "opaque_ne");
                return asBool;
            }
        }

        // i8* (type-erased generic-field read) vs typed struct
        // pointer — same bridge as the eq-branch above, extended
        // to ordered comparisons (`<`, `>`, `<=`, `>=`). The bridge
        // is intentionally NOT applied to `+` / `-` / `*` / `/`:
        // for those, an i8* operand against a String* is the
        // string-concat path (`"" + actual` where actual is a
        // tagged Int), and bitcasting the i8* to String* would
        // turn the tagged int into a garbage pointer derefed by
        // the concat helper. Without this `<`-and-friends gate,
        // `b.value < "expected"` on `Box[String]` arrived at the
        // operator-overloading dispatch with L as i8* (struct test
        // fails) and fell through to MathGen's ICmp on mismatched
        // operand types — LLVM verifier rejects.
        {
            const std::string& op = binOp->op;
            bool isOrderedCmp = (op == "<" || op == ">" || op == "<=" || op == ">=");
            if (isOrderedCmp) {
                Type* i8p = Type::getInt8PtrTy(Context);
                if (L->getType() == i8p && R->getType()->isPointerTy() &&
                    R->getType() != i8p &&
                    R->getType()->getPointerElementType()->isStructTy()) {
                    L = Builder.CreateBitCast(L, R->getType(), "lhs_struct_unbox");
                } else if (R->getType() == i8p && L->getType()->isPointerTy() &&
                           L->getType() != i8p &&
                           L->getType()->getPointerElementType()->isStructTy()) {
                    R = Builder.CreateBitCast(R, L->getType(), "rhs_struct_unbox");
                }
            }
        }

        // Commutative-operator swap: when the RHS is a struct pointer
        // and the LHS isn't, but the operator is commutative
        // (`+`, `*`, `==`, `!=`), swap L↔R so the magic-method
        // dispatch below can resolve through the struct's overload.
        // The motivating case is `3 * "ab"` (Int * String) — Sema
        // accepts it as String repetition (v3.17.0), and we want
        // Codegen to dispatch to `String.__mul(self: String, n: Int)`
        // with the String as receiver. Without the swap, L is i32
        // (not a struct pointer), the dispatch skips entirely, and
        // mathGen emits raw `mul %String*, i32` — IR verifier abort.
        //
        // Except `x + "str"`: concatenation isn't commutative, and the swap
        // produced `"str" + x` (`5 + "a"` gave "a5", `m.get(k) + "!"` gave
        // "!v"). Stringify the left operand instead, so String.__add runs
        // with the operands in source order.
        bool rIsString = R && R->getType()->isPointerTy() &&
            R->getType()->getPointerElementType()->isStructTy() &&
            StructTypes.count("String") &&
            R->getType()->getPointerElementType() == StructTypes["String"];
        if (binOp->op == "+" && rIsString &&
            !(L->getType()->isPointerTy() &&
              L->getType()->getPointerElementType()->isStructTy())) {
            if (L->getType() == Type::getInt8PtrTy(Context)) {
                // Untyped value: declare with the String* return the rest
                // of Codegen uses (getOrInsertFunction reconciles).
                FunctionCallee toStr = TheModule->getOrInsertFunction("quirk_opaque_to_string",
                    FunctionType::get(R->getType(), {Type::getInt8PtrTy(Context)}, false));
                L = Builder.CreateCall(toStr, {L}, "lhs_str");
            } else if (Value* ls = builtinGen->valueToString(L)) {
                if (ls->getType() != R->getType() && ls->getType()->isPointerTy())
                    ls = Builder.CreateBitCast(ls, R->getType());
                L = ls;
            }
        } else if ((binOp->op == "*" || binOp->op == "+" ||
             binOp->op == "==" || binOp->op == "!=") &&
            R && R->getType()->isPointerTy() &&
            R->getType()->getPointerElementType()->isStructTy() &&
            !(L->getType()->isPointerTy() &&
              L->getType()->getPointerElementType()->isStructTy())) {
            std::swap(L, R);
        }

        // Operator overloading: check for magic methods on the left operand struct
        if (L->getType()->isPointerTy() &&
            L->getType()->getPointerElementType()->isStructTy()) {
            StructType* st = cast<StructType>(L->getType()->getPointerElementType());
            std::string sName = st->getName().str();
            if (sName.find("struct.") == 0) sName = sName.substr(7);
            static const std::map<std::string, std::string> opMethods = {
                {"+",  "___add"}, {"-",  "___sub"}, {"*",  "___mul"}, {"/",  "___div"},
                {"%",  "___mod"},
                {"==", "___eq"},  {"!=", "___ne"},  {"<",  "___lt"},  {">",  "___gt"},
                {"<=", "___le"},  {">=", "___ge"},
                {"&",  "___and"}, {"|",  "___or"},  {"^",  "___xor"},
                {"<<", "___lshift"}, {">>", "___rshift"},
            };
            auto it = opMethods.find(binOp->op);
            if (it != opMethods.end()) {
                // Resolve through the per-struct method registry first
                // (gets the full linkage name including any module
                // prefix); fall back to the bare-name form for user
                // structs that live at module root with no prefix.
                Function* magicFn = nullptr;
                // Consult the per-struct method registry, but ONLY
                // dispatch when the method's declared RHS param type
                // can take the actual R value as-is. This keeps the
                // dispatch targeted:
                //
                //   - `xs + ys` (List + List): __add(self, other: List)
                //     — both struct ptrs match. Dispatch fires.
                //   - `s * n`  (String * Int):  __mul(self, n: Int)
                //     — param[1] is i32 and R is i32. Dispatch fires.
                //   - `s + d`  (String + Double): __add(self,
                //     other: String) — param[1] is String*, R is
                //     double. Skip; legacy coercion paths handle it.
                //
                // Before v3.17.0 the gate required both operands be
                // pointers to the SAME struct type — that worked for
                // List + List but ruled out asymmetric ops like
                // String * Int even though their magic methods accept
                // exactly that shape.
                //
                // opMethods value is the post-mangled dunder
                // (`___add` — designed to be appended to the struct
                // name to form `List___add`). The per-struct map is
                // keyed by the BARE dunder (`__add`, one fewer
                // underscore), so strip the leading `_` here.
                std::string bareDunder = it->second;
                if (!bareDunder.empty() && bareDunder[0] == '_') bareDunder = bareDunder.substr(1);
                auto sIt = structMethodNodes.find(sName);
                if (sIt != structMethodNodes.end()) {
                    auto mIt = sIt->second.find(bareDunder);
                    if (mIt != sIt->second.end()) {
                        const std::string& ln = mIt->second->linkageName;
                        Function* candidate = TheModule->getFunction(ln.empty() ? it->second : ln);
                        if (candidate && candidate->arg_size() >= 2 && R) {
                            Type* rhsParam = candidate->getFunctionType()->getParamType(1);
                            bool rhsFits = false;
                            if (R->getType() == rhsParam) {
                                rhsFits = true;
                            } else if (R->getType()->isPointerTy() && rhsParam->isPointerTy()) {
                                // Same-struct pointers (e.g. List* vs
                                // List*) reach here after the type
                                // equality check above; this branch
                                // catches bitcast-compatible pointer
                                // shapes (struct* ↔ struct* where
                                // both wrap the same StructType).
                                Type* re = R->getType()->getPointerElementType();
                                Type* pe = rhsParam->getPointerElementType();
                                if (re == pe) rhsFits = true;
                            } else if (R->getType()->isPointerTy() &&
                                       R->getType()->getPointerElementType()->isIntegerTy(8)) {
                                // Opaque `i8*` (Any) — dispatch fires,
                                // and the coercion block below unboxes
                                // R into whatever the declared param
                                // wants (Int / Double / String*). The
                                // fuzz-found `"bug" * any` case landed
                                // here; without this branch rhsFits
                                // stayed false, magicFn was null, and
                                // Codegen fell through to `mul %String*,
                                // i8*` which the LLVM verifier rejects.
                                rhsFits = true;
                            }
                            if (rhsFits) magicFn = candidate;
                        }
                    }
                }
                if (!magicFn) magicFn = TheModule->getFunction(sName + it->second);
                if (magicFn && magicFn->arg_size() >= 2) {
                    // RHS may not statically match the declared magic-
                    // method param (e.g. `String.__mul(self, n: Int)`
                    // called as `"bug: " * anyVal`). CoerceGen bridges
                    // int↔int width, i8*(Any)→Int/Double/String*, and
                    // pointer bitcasts uniformly — this replaces the
                    // hand-rolled switch that used to live here (the
                    // v5.3.0 fuzz path added the i8*→Int leg one at a
                    // time; now every leg lives in one file).
                    Type* expectedTy = magicFn->getFunctionType()->getParamType(1);
                    Value* rArg = quirk::coerceToType(R, expectedTy, Context, Builder, TheModule.get());
                    Value* res = Builder.CreateCall(magicFn, {L, rArg}, "op_result");
                    // Comparison ops are typed Bool at the Quirk level. Extern
                    // implementations widen the C ABI return to i32, so truncate
                    // back to i1 — otherwise the result boxes as ANY_INT and
                    // prints as 0/1 instead of true/false.
                    static const std::set<std::string> cmpOps = {"==","!=","<","<=",">",">="};
                    if (cmpOps.count(binOp->op) && res->getType()->isIntegerTy() &&
                        !res->getType()->isIntegerTy(1)) {
                        res = Builder.CreateICmpNE(
                            res, ConstantInt::get(res->getType(), 0), "cmp_to_bool");
                    }
                    return res;
                }
            }
        }

        if (binOp->op == "[]") {
            // ... (Keep existing [] logic exactly as is) ...
            if (L->getType()->isPointerTy() && L->getType()->getPointerElementType()->isStructTy()) {
                StructType* st = cast<StructType>(L->getType()->getPointerElementType());
                std::string sName = st->getName().str();
                if (sName.find("struct.") == 0) sName = sName.substr(7);
                if (auto* func = TheModule->getFunction(sName + "___get")) {
                     if (func->arg_size() >= 2) {
                        Type* keyType = func->getFunctionType()->getParamType(1);
                        if (R->getType()->isPointerTy() && R->getType()->getPointerElementType()->isIntegerTy(8) &&
                            keyType->isPointerTy() && keyType->getPointerElementType()->isStructTy()) {
                                 std::vector<Value*> args = {R};
                                 R = structGen->allocateAndInit("String", args);
                        }
                     }
                    return Builder.CreateCall(func, {L, R});
                }
                // Linkage name fallback: e.g. "Map___get" → "Core_Collections_Map_Map___get"
                {
                    Function* func = nullptr;
                    std::string key = sName + "___get";
                    if (functionDeclarations.count(key)) {
                        const std::string& ln = functionDeclarations[key]->linkageName;
                        if (!ln.empty()) func = TheModule->getFunction(ln);
                    }
                    if (func) {
                        if (func->arg_size() >= 2) {
                            Type* keyType = func->getFunctionType()->getParamType(1);
                            if (R->getType()->isPointerTy() && R->getType()->getPointerElementType()->isIntegerTy(8) &&
                                keyType->isPointerTy() && keyType->getPointerElementType()->isStructTy()) {
                                std::vector<Value*> args = {R};
                                R = structGen->allocateAndInit("String", args);
                            }
                            if (R->getType() != keyType && R->getType()->isPointerTy() && keyType->isPointerTy())
                                R = Builder.CreateBitCast(R, keyType);
                        }
                        return Builder.CreateCall(func, {L, R});
                    }
                }
            }
            // String character indexing: `s[i]` is a one-character String
            // (bounds-checked, negative counts from the end).
            if (L->getType()->isPointerTy()) {
                Type* elem = L->getType()->getPointerElementType();
                bool isStrStruct = elem->isStructTy() &&
                    cast<StructType>(elem)->getName().contains("String");
                if (isStrStruct) {
                    Type* i64Ty = Type::getInt64Ty(Context);
                    Type* strPtrTy = L->getType();
                    FunctionCallee getFn = TheModule->getOrInsertFunction(
                        "quirk_string_char_at", strPtrTy, strPtrTy, i64Ty);
                    Value* idx = R;
                    if (!idx->getType()->isIntegerTy(64))
                        idx = Builder.CreateIntCast(idx, i64Ty, true);
                    return Builder.CreateCall(getFn, {L, idx}, "char_at");
                }
            }
            if (L->getType()->isPointerTy() && L->getType()->getPointerElementType()->isIntegerTy(8)) {
                // Untyped value: the runtime looks at what it is (List,
                // Tuple, Map, String). This was a raw pointer read.
                Type* i8p = Type::getInt8PtrTy(Context);
                FunctionCallee idxFn = TheModule->getOrInsertFunction("quirk_opaque_index", i8p, i8p, i8p);
                return Builder.CreateCall(idxFn, {L, boxToVoidPtr(R)}, "dyn_index");
            }
            Value* ptr = Builder.CreateBitCast(L, Type::getInt32PtrTy(Context));
            return Builder.CreateLoad(Type::getInt32Ty(Context), Builder.CreateGEP(Type::getInt32Ty(Context), ptr, R));
        }

        if (binOp->op == "+") {
            auto isStringType = [&](Value* v) {
                if (v->getType()->isPointerTy()) {
                    Type* el = v->getType()->getPointerElementType();
                    if (el->isStructTy() && cast<StructType>(el)->getName().contains("String")) return true;
                    if (el->isIntegerTy(8)) return true; // Any / i8*
                }
                return false;
            };

            // Don't trigger string concat when an opaque i8* is mixed
            // with a plain numeric type — that case goes through
            // arithmetic unboxing (e.g. nonlocal cell values). Also
            // suppress when BOTH sides are opaque i8* (no struct type
            // info): default to numeric. The arithmetic unbox in
            // MathGen handles both encodings (Any* heap-box, tagged
            // int), so we won't crash on a real String pair — at
            // worst we'd get a garbage int. Real String literals are
            // always typed as `%String*` not `i8*`, so they take the
            // string-concat branch correctly.
            bool lOpaque = L->getType()->isPointerTy() && L->getType()->getPointerElementType()->isIntegerTy(8);
            bool rOpaque = R->getType()->isPointerTy() && R->getType()->getPointerElementType()->isIntegerTy(8);
            bool lNum = L->getType()->isIntegerTy() || L->getType()->isDoubleTy();
            bool rNum = R->getType()->isIntegerTy() || R->getType()->isDoubleTy();
            bool suppressString = (lOpaque && rNum) || (rOpaque && lNum) || (lOpaque && rOpaque);

            if (!suppressString && (isStringType(L) || isStringType(R))) {
                auto makeString = [&](Value* val) -> Value* {
                    Type* ty = val->getType();
                    // 1. Already a String Struct
                    if (ty->isPointerTy() && ty->getPointerElementType()->isStructTy()) {
                        StructType* st = cast<StructType>(ty->getPointerElementType());
                        if (st->getName().contains("String")) return val;
                        // ... (keep __str call logic) ...
                        std::string sName = st->getName().str();
                        if (sName.find("struct.") == 0) sName = sName.substr(7);
                        { size_t d = sName.find('.'); if (d != std::string::npos && std::isdigit((unsigned char)sName[d+1])) sName = sName.substr(0, d); }
                        // Try direct name, then walk inheritance hierarchy for __str
                        auto findStr = [&](const std::string& t) -> Function* {
                            Function* f = TheModule->getFunction(t + "___str");
                            if (!f) { std::string sfx = t + "___str"; for (auto& F : *TheModule) if (F.getName().endswith(sfx)) { f = &F; break; } }
                            if (!f) f = TheModule->getFunction(t + "__str");
                            return f;
                        };
                        Function* strFunc = findStr(sName);
                        Value* strSelf = val;
                        if (!strFunc) {
                            std::string cur = sName;
                            while (!strFunc && structHierarchy.count(cur) && !structHierarchy[cur].empty()) {
                                cur = structHierarchy[cur][0];
                                strFunc = findStr(cur);
                                if (strFunc && StructTypes.count(cur))
                                    strSelf = Builder.CreateBitCast(val, PointerType::getUnqual(StructTypes[cur]));
                            }
                        }
                        strFunc = structGen->virtualStr(sName, strFunc);   // subclass __str
                        if (strFunc) {
                            Value* ret = Builder.CreateCall(strFunc, {strSelf});
                            if (ret->getType()->isPointerTy() && ret->getType()->getPointerElementType()->isIntegerTy(8)) {
                                std::vector<Value*> boxArgs = {ret};
                                return structGen->allocateAndInit("String", boxArgs);
                            }
                            return ret;
                        }
                        // Last resort: call GC_malloc + init an empty string
                        return structGen->allocateAndInit("String", std::vector<Value*>{Builder.CreateGlobalStringPtr("[object]")});
                    }
                    
                    // Opaque i8* (Any-typed return from map.get etc.) — may be String* or tagged int.
                    // quirk_opaque_to_string handles both cases correctly.
                    if (ty->isPointerTy() && ty->getPointerElementType()->isIntegerTy(8)) {
                        StructType* strTy = StructTypes["String"];
                        Function* toStrFn = TheModule->getFunction("quirk_opaque_to_string");
                        if (!toStrFn) {
                            FunctionType* ft = FunctionType::get(
                                PointerType::getUnqual(strTy), {Type::getInt8PtrTy(Context)}, false);
                            toStrFn = Function::Create(ft, Function::ExternalLinkage,
                                "quirk_opaque_to_string", TheModule.get());
                        }
                        return Builder.CreateCall(toStrFn, {val});
                    }

                    if (ty->isIntegerTy(64) || ty->isIntegerTy(32)) {
                        if (auto* f = TheModule->getFunction("Core_Primitives_Int_str"))
                            return Builder.CreateCall(f, {Builder.CreateSExtOrTrunc(val, Type::getInt64Ty(Context))});
                    }
                    if (ty->isDoubleTy()) { if (auto* f = TheModule->getFunction("Core_Primitives_Double_str")) return Builder.CreateCall(f, {val}); }
                    if (ty->isIntegerTy(1)) {
                        if (auto* f = TheModule->getFunction("Core_Primitives_Bool_str")) {
                            Value* ext = Builder.CreateZExt(val, Type::getInt32Ty(Context));
                            return Builder.CreateCall(f, {ext});
                        }
                    }
                    return nullptr; 
                };

                Value* strL = makeString(L);
                Value* strR = makeString(R);

                if (strL && strR) {
                    Function* addFunc = TheModule->getFunction("Core_String_String___add");
                    if (addFunc) return Builder.CreateCall(addFunc, {strL, strR});
                }
                // If makeString failed for one side, don't fall through to integer add
                return nullptr;
            }
        }
        // Struct operator overloading: ==, !=, <, <=, >, >=
        static const std::map<std::string,std::string> opToMagic = {
            {"==","__eq"}, {"!=","__ne"}, {"<","__lt"}, {"<=","__le"}, {">","__gt"},{">=","__ge"}
        };
        if (opToMagic.count(binOp->op) &&
            L->getType()->isPointerTy() && R->getType()->isPointerTy()) {
            Type* elTy = L->getType()->getPointerElementType();
            if (elTy->isStructTy()) {
                std::string sName = cast<StructType>(elTy)->getName().str();
                if (sName.find("struct.") == 0) sName = sName.substr(7);

                auto resolveFunc = [&](const std::string& suffix) -> Function* {
                    Function* f = TheModule->getFunction(sName + "___" + suffix.substr(2));
                    if (!f) {
                        // Search for struct-specific match to avoid picking up wrong type's method.
                        std::string target = sName + "___" + suffix.substr(2);
                        for (auto& F : *TheModule)
                            if (F.getName().contains(target)) { f = &F; break; }
                    }
                    return f;
                };

                std::string magicName = opToMagic.at(binOp->op);
                Function* opFunc = resolveFunc(magicName);
                // !=  falls back to !__eq if __ne is not defined
                bool negated = false;
                if (!opFunc && binOp->op == "!=") {
                    opFunc = resolveFunc("__eq");
                    negated = true;
                }
                if (opFunc) {
                    Value* result = Builder.CreateCall(opFunc, {L, R}, "cmp_result");
                    if (negated) {
                        // __eq returns i32 (Bool widened for C ABI). CreateNot
                        // on i32 1 yields -2; we want 0/1, so compare to 0.
                        result = Builder.CreateICmpEQ(
                            result, ConstantInt::get(result->getType(), 0), "cmp_ne");
                    } else if (result->getType()->isIntegerTy() &&
                               !result->getType()->isIntegerTy(1)) {
                        // Truncate widened i32 Bool to i1 so the result is
                        // typed Bool — matters for boxing/printing.
                        result = Builder.CreateICmpNE(
                            result, ConstantInt::get(result->getType(), 0), "cmp_to_bool");
                    }
                    return result;
                }
                // No __eq: `==` / `!=` between two different struct types
                // (a base and a subclass — Sema allows only related ones)
                // compares identity; ICmp needs one pointer type.
                if ((binOp->op == "==" || binOp->op == "!=") && L->getType() != R->getType() &&
                    R->getType()->getPointerElementType()->isStructTy()) {
                    Type* i8p = Type::getInt8PtrTy(Context);
                    Value* lp = Builder.CreateBitCast(L, i8p);
                    Value* rp = Builder.CreateBitCast(R, i8p);
                    return binOp->op == "==" ? Builder.CreateICmpEQ(lp, rp, "same_obj")
                                             : Builder.CreateICmpNE(lp, rp, "other_obj");
                }
            }
        }
        if (binOp->op == "??") {
            if (!L) return R;
            if (!L->getType()->isPointerTy()) return L; // non-pointer can't be null
            Value* isNull = Builder.CreateICmpEQ(
                L, Constant::getNullValue(L->getType()), "coalesce_isnull");
            Value* rhs = R ? R : Constant::getNullValue(L->getType());
            // `x ?? 0` with `x: Int?` — Sema types the result as Int, so
            // unbox the LHS and select natively. (Previously the RHS was
            // replaced with null and the fallback silently dropped.)
            if (rhs->getType()->isIntegerTy(64) || rhs->getType()->isIntegerTy(32) || rhs->getType()->isDoubleTy()) {
                Value* unboxed = emitUnboxToType(L, rhs->getType());
                return Builder.CreateSelect(isNull, rhs, unboxed, "coalesce");
            }
            if (rhs->getType() != L->getType()) {
                if (rhs->getType()->isPointerTy())
                    rhs = Builder.CreateBitCast(rhs, L->getType(), "coalesce_cast");
                else
                    rhs = Builder.CreateBitCast(emitBox(rhs), L->getType(), "coalesce_box");
            }
            return Builder.CreateSelect(isNull, rhs, L, "coalesce");
        }

        // Arithmetic that reached the numeric path with a pointer operand
        // (no overload matched — e.g. `s * item` where Sema saw `item` as
        // Any but its LLVM value is a String*) has no valid lowering;
        // `mul %String*, %String*` crashed the compiler with malformed IR.
        // Throw a TypeError at runtime instead.
        // (Opaque i8* operands are fine — MathGen unboxes them; only a
        // struct pointer has no numeric lowering.)
        auto isStructPtr = [](Value* v) {
            return v->getType()->isPointerTy() && v->getType()->getPointerElementType()->isStructTy();
        };
        if ((binOp->op == "+" || binOp->op == "-" || binOp->op == "*" ||
             binOp->op == "/" || binOp->op == "%" || MathGen::isBitwiseOp(binOp->op)) && L && R &&
            (isStructPtr(L) || isStructPtr(R))) {
            auto tyName = [&](Type* t) -> std::string {
                if (t->isIntegerTy(1)) return "Bool";
                if (t->isIntegerTy()) return "Int";
                if (t->isDoubleTy()) return "Double";
                if (t->isPointerTy() && t->getPointerElementType()->isStructTy()) {
                    std::string n = cast<StructType>(t->getPointerElementType())->getName().str();
                    if (n.rfind("struct.", 0) == 0) n = n.substr(7);
                    auto dn = builtinGen->displayNames.find(n);
                    return dn != builtinGen->displayNames.end() ? dn->second : n;
                }
                return "Any";
            };
            std::string msg = "unsupported operand types for '" + binOp->op + "': '" +
                              tyName(L->getType()) + "' and '" + tyName(R->getType()) + "'";
            FunctionCallee thrower = TheModule->getOrInsertFunction("quirk_throw_exception",
                FunctionType::get(Type::getVoidTy(Context),
                                  {Type::getInt8PtrTy(Context), Type::getInt8PtrTy(Context)}, false));
            Builder.CreateCall(thrower, {Builder.CreateGlobalStringPtr("TypeError"),
                                         Builder.CreateGlobalStringPtr(msg)});
            Builder.CreateUnreachable();
            Function* fn = Builder.GetInsertBlock()->getParent();
            Builder.SetInsertPoint(BasicBlock::Create(Context, "after_type_error", fn));
            return Constant::getNullValue(L->getType());
        }
        return mathGen->generateBinaryOp(binOp->op, L, R);
    }

    if (auto member = dynamic_cast<MemberAccessNode*>(node)) {
        // `pages.Home` as a value (a module's struct): its constructor.
        if (auto* lit = dynamic_cast<LiteralNode*>(member->object.get())) {
            if (!varGen->exists(lit->value) && activeModuleAliases.count(lit->value)
                && constructibleStructs.count(member->memberName) && StructTypes.count(member->memberName))
                if (Value* cb = emitThunkAsCallable(getOrCreateConstructorThunk(member->memberName))) return cb;
            // `syntax.DOC`: a module's top-level constant / variable — the
            // global itself (a local named DOC doesn't shadow it here).
            if (!varGen->exists(lit->value) && activeModuleAliases.count(lit->value))
                if (GlobalVariable* gv = varGen->getGlobal(member->memberName))
                    return Builder.CreateLoad(gv->getValueType(), gv, member->memberName);
        }
        // Enum variant access: Direction.North
        if (auto* lit = dynamic_cast<LiteralNode*>(member->object.get())) {
            if (enumVariants.count(lit->value)) {
                // `EnumName.values` — return a fresh List of the
                // backing values (String/Int) for backed enums, or the
                // variant names as Strings for unbacked. Built lazily
                // each call from the packed global; cheap because the
                // packed bytes are immutable and the List itself is
                // GC-allocated.
                if ((member->memberName == "values" ||
                     member->memberName == "names" ||
                     member->memberName == "variants") && backedEnums.count(lit->value)) {
                    const BackedEnumInfo& info = backedEnums[lit->value];
                    Type* i32 = Type::getInt32Ty(Context);
                    Type* i8p = Type::getInt8PtrTy(Context);
                    Type* listPtrTy = PointerType::getUnqual(StructTypes["List"]);
                    Value* count = ConstantInt::get(i32, info.values.size());

                    // `.names` always walks the names-only packed
                    // global (variant identifiers as Strings), never
                    // the backing values. For unbacked enums the two
                    // blobs are content-identical; emitting both
                    // keeps the codegen branch flat.
                    if (member->memberName == "names") {
                        GlobalVariable* namesGv =
                            TheModule->getNamedGlobal("__" + lit->value + "_names");
                        FunctionCallee fn = TheModule->getOrInsertFunction(
                            "quirk_enum_values_str",
                            FunctionType::get(listPtrTy, {i8p, i32}, false));
                        Value* asI8p = Builder.CreateBitCast(namesGv, i8p);
                        return Builder.CreateCall(fn, {asI8p, count});
                    }

                    // `.variants` — List of ordinals (0..n-1). Each
                    // variant lowers to its i32 ordinal at runtime,
                    // so the "list of variant instances" reduces to
                    // `[0, 1, ..., n-1]` boxed as Any-ints. Reuse
                    // quirk_enum_variants which builds that range
                    // directly, no packed input needed.
                    if (member->memberName == "variants") {
                        FunctionCallee fn = TheModule->getOrInsertFunction(
                            "quirk_enum_variants",
                            FunctionType::get(listPtrTy, {i32}, false));
                        return Builder.CreateCall(fn, {count});
                    }

                    // `.values`
                    GlobalVariable* packedGv = TheModule->getNamedGlobal("__" + lit->value + "_packed");
                    if (info.backingType == "Int") {
                        Type* i64 = Type::getInt64Ty(Context);
                        FunctionCallee fn = TheModule->getOrInsertFunction(
                            "quirk_enum_values_int",
                            FunctionType::get(listPtrTy,
                                {PointerType::getUnqual(i64), i32}, false));
                        Value* asI64p = Builder.CreateBitCast(packedGv, PointerType::getUnqual(i64));
                        return Builder.CreateCall(fn, {asI64p, count});
                    }
                    if (info.backingType == "Double") {
                        Type* dbl = Type::getDoubleTy(Context);
                        FunctionCallee fn = TheModule->getOrInsertFunction(
                            "quirk_enum_values_double",
                            FunctionType::get(listPtrTy,
                                {PointerType::getUnqual(dbl), i32}, false));
                        Value* asDp = Builder.CreateBitCast(packedGv, PointerType::getUnqual(dbl));
                        return Builder.CreateCall(fn, {asDp, count});
                    }
                    FunctionCallee fn = TheModule->getOrInsertFunction(
                        "quirk_enum_values_str",
                        FunctionType::get(listPtrTy, {i8p, i32}, false));
                    Value* asI8p = Builder.CreateBitCast(packedGv, i8p);
                    return Builder.CreateCall(fn, {asI8p, count});
                }
                const auto& variants = enumVariants[lit->value];
                auto it = std::find(variants.begin(), variants.end(), member->memberName);
                if (it != variants.end()) {
                    int idx = (int)std::distance(variants.begin(), it);
                    return ConstantInt::get(Type::getInt32Ty(Context), idx);
                }
            }
        }

        // `instance.ordinal` — at runtime an enum instance IS already
        // an i32 (its declaration-order index), so `.ordinal` is just
        // a pass-through of the underlying value. Handled identically
        // for the three carrier shapes (binding, chained variant,
        // struct field) by evaluating member->object directly. No
        // runtime call needed.
        if (member->memberName == "ordinal") {
            std::string enumName;
            if (auto* lit = dynamic_cast<LiteralNode*>(member->object.get())) {
                auto it = varEnumTypes.find(lit->value);
                if (it != varEnumTypes.end()) enumName = it->second;
            } else if (auto* innerMem = dynamic_cast<MemberAccessNode*>(member->object.get())) {
                if (auto* innerLit = dynamic_cast<LiteralNode*>(innerMem->object.get())) {
                    if (backedEnums.count(innerLit->value)) {
                        enumName = innerLit->value;
                    } else {
                        std::string ownerStruct;
                        if (innerLit->value == "self") ownerStruct = currentCodegenClass;
                        else {
                            Value* v = varGen->resolveVariable(innerLit->value);
                            if (v && v->getType()->isPointerTy() &&
                                v->getType()->getPointerElementType()->isStructTy()) {
                                StructType* st = cast<StructType>(v->getType()->getPointerElementType());
                                std::string sName = st->getName().str();
                                if (sName.find("struct.") == 0) sName = sName.substr(7);
                                ownerStruct = sName;
                            }
                        }
                        if (!ownerStruct.empty()) {
                            auto& fields = structFieldTypes[ownerStruct];
                            auto fIt = fields.find(innerMem->memberName);
                            if (fIt != fields.end() && backedEnums.count(fIt->second))
                                enumName = fIt->second;
                        }
                    }
                }
            }
            if (!enumName.empty()) {
                Value* ord = handleExpression(member->object.get());
                // The ordinal is an i32 variant index; `.ordinal` is an Int.
                // Defensive: varGen may hand back an i8* in some
                // closure-capture paths.
                if (ord->getType()->isPointerTy())
                    return quirk::decodeUntypedInt(Context, TheModule.get(), Builder, ord);
                return Builder.CreateSExtOrTrunc(ord, Type::getInt64Ty(Context));
            }
        }

        // Backed-enum `.value` reverse lookup. Three shapes get here:
        //   g.value              — g is an enum-typed binding tracked
        //                          via varEnumTypes
        //   Gender.Other.value   — chained member access; the inner
        //                          MemberAccess names the enum directly
        //   self.gender.value    — struct field of enum type; looked
        //                          up via structFieldTypes
        if (member->memberName == "value") {
            std::string enumName;
            if (auto* lit = dynamic_cast<LiteralNode*>(member->object.get())) {
                auto it = varEnumTypes.find(lit->value);
                if (it != varEnumTypes.end()) enumName = it->second;
            } else if (auto* innerMem = dynamic_cast<MemberAccessNode*>(member->object.get())) {
                if (auto* innerLit = dynamic_cast<LiteralNode*>(innerMem->object.get())) {
                    if (backedEnums.count(innerLit->value)) {
                        enumName = innerLit->value;  // Gender.Other.value
                    } else {
                        // Probably struct-field access: object.field.value.
                        // Resolve via the owning struct's field-type map.
                        // For `self.field`, the struct is currentCodegenClass.
                        // For `x.field`, look up x's type in varEnumTypes
                        // (handles e.g. `user := User(...); user.gender.value`).
                        std::string ownerStruct;
                        if (innerLit->value == "self") {
                            ownerStruct = currentCodegenClass;
                        } else {
                            auto t = varEnumTypes.find(innerLit->value);
                            if (t == varEnumTypes.end()) {
                                // Fallback: query varGen for the declared type
                                Value* v = varGen->resolveVariable(innerLit->value);
                                if (v && v->getType()->isPointerTy() &&
                                    v->getType()->getPointerElementType()->isStructTy()) {
                                    StructType* st = cast<StructType>(v->getType()->getPointerElementType());
                                    std::string sName = st->getName().str();
                                    if (sName.find("struct.") == 0) sName = sName.substr(7);
                                    ownerStruct = sName;
                                }
                            }
                        }
                        if (!ownerStruct.empty()) {
                            auto& fields = structFieldTypes[ownerStruct];
                            auto fIt = fields.find(innerMem->memberName);
                            if (fIt != fields.end() && backedEnums.count(fIt->second))
                                enumName = fIt->second;
                        }
                    }
                }
            }
            if (!enumName.empty() && backedEnums.count(enumName)) {
                const BackedEnumInfo& info = backedEnums[enumName];
                Value* ordinal = handleExpression(member->object.get());
                Type* i32 = Type::getInt32Ty(Context);
                Type* i8p = Type::getInt8PtrTy(Context);
                GlobalVariable* packedGv = TheModule->getNamedGlobal("__" + enumName + "_packed");
                Value* packedPtr = Builder.CreateBitCast(packedGv, i8p);
                Value* count     = ConstantInt::get(i32, info.values.size());
                if (info.backingType == "Int") {
                    FunctionCallee fn = TheModule->getOrInsertFunction(
                        "quirk_enum_value_int",
                        FunctionType::get(Type::getInt64Ty(Context), {i32, i8p, i32}, false));
                    return Builder.CreateCall(fn, {ordinal, packedPtr, count});
                }
                if (info.backingType == "Double") {
                    Type* dbl = Type::getDoubleTy(Context);
                    FunctionCallee fn = TheModule->getOrInsertFunction(
                        "quirk_enum_value_double",
                        FunctionType::get(dbl, {i32, PointerType::getUnqual(dbl), i32}, false));
                    Value* packedD = Builder.CreateBitCast(packedGv, PointerType::getUnqual(dbl));
                    return Builder.CreateCall(fn, {ordinal, packedD, count});
                }
                FunctionCallee fn = TheModule->getOrInsertFunction(
                    "quirk_enum_value_str",
                    FunctionType::get(
                        PointerType::getUnqual(StructTypes["String"]),
                        {i32, i8p, i32}, false));
                return Builder.CreateCall(fn, {ordinal, packedPtr, count});
            }
        }

        // Magic attribute: __name → struct name string
        // If accessed on a Type* instance (e.g. self.__class.__name), read field 0.
        // Otherwise return the compile-time enclosing class name.
        if (member->memberName == "__name") {
            Value* obj = handleExpression(member->object.get());
            if (obj && obj->getType()->isPointerTy() && StructTypes.count("Type")) {
                llvm::Type* elTy = obj->getType()->getPointerElementType();
                if (elTy == StructTypes["Type"]) {
                    Value* fieldPtr = Builder.CreateStructGEP(StructTypes["Type"], obj, 0, "type_name_ptr");
                    return Builder.CreateLoad(PointerType::getUnqual(StructTypes["String"]), fieldPtr, "type_name");
                }
            }
            Value* rawPtr = Builder.CreateGlobalStringPtr(currentCodegenClass);
            return structGen->allocateAndInit("String", std::vector<Value*>{rawPtr});
        }

        // Magic attribute: __parent → parent struct name string (only valid on Type* instances)
        if (member->memberName == "__parent") {
            Value* obj = handleExpression(member->object.get());
            if (obj && obj->getType()->isPointerTy() && StructTypes.count("Type")) {
                llvm::Type* elTy = obj->getType()->getPointerElementType();
                if (elTy == StructTypes["Type"]) {
                    Value* fieldPtr = Builder.CreateStructGEP(StructTypes["Type"], obj, 1, "type_parent_ptr");
                    return Builder.CreateLoad(PointerType::getUnqual(StructTypes["String"]), fieldPtr, "type_parent");
                }
            }
            // Fallback: return compile-time parent name from structHierarchy
            std::string parentName = (!structHierarchy[currentCodegenClass].empty())
                ? structHierarchy[currentCodegenClass][0] : "";
            Value* rawPtr = Builder.CreateGlobalStringPtr(parentName);
            return structGen->allocateAndInit("String", std::vector<Value*>{rawPtr});
        }

        // Magic attribute: self.__class → Type{ name, parent } instance
        if (member->memberName == "__class") {
            StructType* typeST = StructTypes.count("Type") ? StructTypes["Type"] : nullptr;
            if (!typeST || typeST->isOpaque()) return nullptr;

            std::string parentName = (!structHierarchy[currentCodegenClass].empty())
                ? structHierarchy[currentCodegenClass][0] : "";

            const auto& DL = TheModule->getDataLayout();
            uint64_t sz = DL.getTypeAllocSize(typeST);
            if (sz == 0) sz = 1;
            Value* raw    = structGen->emitQuirkAlloc(structGen->objectTypeId("Type"),
                ConstantInt::get(Type::getInt64Ty(Context), sz));
            Value* typePtr = Builder.CreateBitCast(raw, PointerType::getUnqual(typeST));

            auto makeStr = [&](const std::string& s) {
                return structGen->allocateAndInit("String", std::vector<Value*>{Builder.CreateGlobalStringPtr(s)});
            };
            Builder.CreateStore(makeStr(currentCodegenClass), Builder.CreateStructGEP(typeST, typePtr, 0));
            Builder.CreateStore(makeStr(parentName),          Builder.CreateStructGEP(typeST, typePtr, 1));
            return typePtr;
        }

        Value* objPtr = handleExpression(member->object.get());

        // Handle double pointer dereference
        if (objPtr && objPtr->getType()->isPointerTy() &&
            objPtr->getType()->getPointerElementType()->isPointerTy()) {
            objPtr = Builder.CreateLoad(objPtr->getType()->getPointerElementType(), objPtr);
        }

        // Numeric tuple field access: `t.0`, `t.1`, ... Equivalent to
        // `t[0]` but using dot-notation. We detect it before the generic
        // member-access path so a Tuple's `.N` calls the runtime helper
        // rather than searching for a named field that doesn't exist.
        // Also handles i8* (Any) receivers — the common case of
        // `pairs.get(i).0` where `pairs: List<Tuple>`. At runtime the
        // i8* points at a Tuple struct, so a bitcast is safe; if it
        // doesn't, `Core_Collections_Tuple_Tuple___get` returns NULL
        // for out-of-bounds and the caller sees null instead of UB.
        if (objPtr && !member->memberName.empty() &&
            std::all_of(member->memberName.begin(), member->memberName.end(),
                        [](char c) { return std::isdigit(static_cast<unsigned char>(c)); }) &&
            StructTypes.count("Tuple")) {
            Type* tuplePtrTy = PointerType::getUnqual(StructTypes["Tuple"]);
            Type* elt = objPtr->getType()->isPointerTy()
                ? objPtr->getType()->getPointerElementType()
                : nullptr;
            bool isTuple = elt && elt == StructTypes["Tuple"];
            bool isOpaqueAny = elt && elt->isIntegerTy(8);
            if (isTuple || isOpaqueAny) {
                Function* getFn = TheModule->getFunction("Core_Collections_Tuple_Tuple___get");
                if (!getFn) {
                    FunctionType* ft = FunctionType::get(Type::getInt8PtrTy(Context),
                        {tuplePtrTy, Type::getInt64Ty(Context)}, false);
                    getFn = Function::Create(ft, Function::ExternalLinkage,
                        "Core_Collections_Tuple_Tuple___get", TheModule.get());
                }
                Value* tupPtr = isOpaqueAny
                    ? Builder.CreateBitCast(objPtr, tuplePtrTy, "any_as_tuple")
                    : objPtr;
                int idx = std::stoi(member->memberName);
                return Builder.CreateCall(getFn,
                    {tupPtr, ConstantInt::get(getFn->getFunctionType()->getParamType(1), idx)},
                    "tup_" + member->memberName);
            }
        }

        // A struct field read from an untyped value (Sema set dynFieldType).
        if (!member->dynFieldType.empty() && objPtr && objPtr->getType()->isPointerTy() &&
            objPtr->getType()->getPointerElementType()->isIntegerTy(8)) {
            if (!member->isSafeAccess) {
                if (Value* v = emitDynamicField(member->memberName, objPtr, member->dynFieldType)) return v;
            } else {
                // obj?.field: null stays null (zero for a primitive field).
                Function* fnc = Builder.GetInsertBlock()->getParent();
                BasicBlock* preBB  = Builder.GetInsertBlock();
                BasicBlock* readBB = BasicBlock::Create(Context, "dynf_safe", fnc);
                BasicBlock* doneBB = BasicBlock::Create(Context, "dynf_safe_done", fnc);
                Builder.CreateCondBr(Builder.CreateICmpEQ(objPtr, Constant::getNullValue(objPtr->getType())),
                                     doneBB, readBB);
                Builder.SetInsertPoint(readBB);
                Value* v = emitDynamicField(member->memberName, objPtr, member->dynFieldType);
                if (!v) v = ConstantPointerNull::get(cast<PointerType>(Type::getInt8PtrTy(Context)));
                BasicBlock* readEnd = Builder.GetInsertBlock();
                Builder.CreateBr(doneBB);
                Builder.SetInsertPoint(doneBB);
                PHINode* phi = Builder.CreatePHI(v->getType(), 2, "dynf_safe_r");
                phi->addIncoming(Constant::getNullValue(v->getType()), preBB);
                phi->addIncoming(v, readEnd);
                return phi;
            }
        }

        // --- FIX 2: Enable Member Access on Any (Assume String) ---
        if (objPtr && objPtr->getType()->isPointerTy() &&
            objPtr->getType()->getPointerElementType()->isIntegerTy(8)) {
            // It's Any (i8*). Cast it to String* so we can find members like .to_int()
            if (StructTypes.count("String")) {
                objPtr = Builder.CreateBitCast(objPtr, PointerType::getUnqual(StructTypes["String"]));
            }
        }
        // ----------------------------------------------------------

        // Safe field access: obj?.field — emit a null-branch so a null obj
        // produces null-of-field-type instead of a segfault. Mirrors the
        // safe-call path above for obj?.method().
        if (member->isSafeAccess && objPtr && objPtr->getType()->isPointerTy()) {
            Function* parentFunc = Builder.GetInsertBlock()->getParent();
            BasicBlock* preBB    = Builder.GetInsertBlock();
            BasicBlock* doReadBB = BasicBlock::Create(Context, "safe_field", parentFunc);
            BasicBlock* afterBB  = BasicBlock::Create(Context, "safe_field_after");
            Value* wasNull = Builder.CreateICmpEQ(objPtr, Constant::getNullValue(objPtr->getType()), "safe_field_isnull");
            Builder.CreateCondBr(wasNull, afterBB, doReadBB);

            Builder.SetInsertPoint(doReadBB);
            Value* val = structGen->generateMemberAccess(objPtr, member->memberName);
            BasicBlock* readEndBB = Builder.GetInsertBlock();
            if (!readEndBB->getTerminator()) Builder.CreateBr(afterBB);

            parentFunc->getBasicBlockList().push_back(afterBB);
            Builder.SetInsertPoint(afterBB);
            if (val && !val->getType()->isVoidTy()) {
                PHINode* phi = Builder.CreatePHI(val->getType(), 2, "safe_field_result");
                phi->addIncoming(Constant::getNullValue(val->getType()), preBB);
                phi->addIncoming(val, readEndBB);
                if (!phi->getType()->isPointerTy()) safeNullFlags[phi] = wasNull;
                return phi;
            }
            return nullptr;
        }

        if (structGen->getMemberPtr(objPtr, member->memberName) || member->memberName == "length")
            guardReceiver(member->object.get(), objPtr, "read", member->memberName);
        Value* fieldVal = structGen->generateMemberAccess(objPtr, member->memberName);
        if (fieldVal) return fieldVal;

        // Property accessor: `obj.name` (no parens) — when no field of
        // that name exists, look for a zero-arg method and auto-call it.
        // Lets users define computed properties like `area`, `is_done`,
        // `length`, etc. without parens at the call site. Methods with
        // arguments still require `obj.method(args)`.
        if (objPtr && objPtr->getType()->isPointerTy()
            && objPtr->getType()->getPointerElementType()->isStructTy()) {
            std::string structName = cast<StructType>(objPtr->getType()->getPointerElementType())->getName().str();
            if (structName.rfind("struct.", 0) == 0) structName = structName.substr(7);
            // Resolve <Struct>_<name> first, then the magic-method form;
            // walk up the parent chain so inherited properties work too
            // (`t.length` on `struct Tag: String`).
            auto findProp = [&](const std::string& sn) -> Function* {
                Function* f = TheModule->getFunction(sn + "_" + member->memberName);
                if (!f) f = resolveFunction(sn + "_" + member->memberName);
                if (!f) f = TheModule->getFunction(sn + "___" + member->memberName);
                if (!f) f = resolveFunction(sn + "___" + member->memberName);
                return f;
            };
            Function* propFn = findProp(structName);
            std::string current = structName;
            while (!propFn && structHierarchy.count(current) && !structHierarchy[current].empty()) {
                current = structHierarchy[current][0];
                propFn = findProp(current);
            }
            // Only auto-call zero-arg (the `self` param is the one arg).
            if (propFn && propFn->arg_size() == 1) {
                Value* arg = objPtr;
                Type* expected = propFn->getFunctionType()->getParamType(0);
                if (arg->getType() != expected && arg->getType()->isPointerTy() && expected->isPointerTy()) {
                    arg = Builder.CreateBitCast(arg, expected);
                }
                return Builder.CreateCall(propFn, {arg}, member->memberName);
            }
        }
        return nullptr;
    }

    if (auto c = dynamic_cast<ConstructorNode*>(node)) return handleConstructor(c);

    if (auto tern = dynamic_cast<TernaryNode*>(node)) {
        Value* cond = handleExpression(tern->condition.get());
        if (!cond) return nullptr;

        Value* condBool;
        if (cond->getType()->isIntegerTy(1))
            condBool = cond;
        else if (cond->getType()->isPointerTy())
            condBool = Builder.CreateICmpNE(cond, Constant::getNullValue(cond->getType()), "tern_cond");
        else if (cond->getType()->isIntegerTy())
            condBool = Builder.CreateICmpNE(cond, ConstantInt::get(cond->getType(), 0), "tern_cond");
        else if (cond->getType()->isDoubleTy())
            condBool = Builder.CreateFCmpONE(cond, ConstantFP::get(cond->getType(), 0.0), "tern_cond");
        else
            condBool = cond;

        Function* parentFunc = Builder.GetInsertBlock()->getParent();
        BasicBlock* thenBB  = BasicBlock::Create(Context, "tern_then", parentFunc);
        BasicBlock* elseBB  = BasicBlock::Create(Context, "tern_else");
        BasicBlock* mergeBB = BasicBlock::Create(Context, "tern_merge");

        Builder.CreateCondBr(condBool, thenBB, elseBB);

        Builder.SetInsertPoint(thenBB);
        Value* thenVal = handleExpression(tern->thenExpr.get());
        BasicBlock* thenEndBB = Builder.GetInsertBlock();
        if (!thenEndBB->getTerminator()) Builder.CreateBr(mergeBB);

        parentFunc->getBasicBlockList().push_back(elseBB);
        Builder.SetInsertPoint(elseBB);
        Value* elseVal = handleExpression(tern->elseExpr.get());
        BasicBlock* elseEndBB = Builder.GetInsertBlock();
        if (!elseEndBB->getTerminator()) Builder.CreateBr(mergeBB);

        parentFunc->getBasicBlockList().push_back(mergeBB);
        Builder.SetInsertPoint(mergeBB);

        if (!thenVal || !elseVal || thenVal->getType()->isVoidTy() || elseVal->getType()->isVoidTy())
            return nullptr;

        // One side untyped (a pointer: `m[k]`, an Any), the other an Int /
        // Bool / Double: the number is boxed, at the end of its own branch
        // (before its jump here). The phi mixed an i8* and an i64: an LLVM
        // assert, `m.has(k) ? m[k] : 13` crashed the compiler (7.80.0).
        if (thenVal->getType()->isPointerTy() != elseVal->getType()->isPointerTy()) {
            bool thenScalar = !thenVal->getType()->isPointerTy();
            Value* scalar = thenScalar ? thenVal : elseVal;
            Type* st = scalar->getType();
            if (st->isIntegerTy() || st->isDoubleTy()) {
                BasicBlock* at = thenScalar ? thenEndBB : elseEndBB;
                auto saved = Builder.saveIP();
                if (Instruction* t = at->getTerminator()) Builder.SetInsertPoint(t);
                else Builder.SetInsertPoint(at);
                Value* boxed = boxToVoidPtr(scalar);
                Builder.restoreIP(saved);
                if (thenScalar) thenVal = boxed; else elseVal = boxed;
            }
        }
        Type* thenTy = thenVal->getType();
        Type* elseTy = elseVal->getType();
        if (thenTy != elseTy && thenTy->isPointerTy() && elseTy->isPointerTy()) {
            // At the end of the else branch, before its jump here. Made in
            // this block, the cast sat ahead of the phi and the phi took it
            // as coming from the else branch, where it doesn't exist:
            // `x != null ? x : Derived()` (a Base and a Derived) was invalid
            // IR, and the optimiser crashed on it.
            IRBuilder<> atElse(Context);
            if (Instruction* t = elseEndBB->getTerminator()) atElse.SetInsertPoint(t);
            else atElse.SetInsertPoint(elseEndBB);
            elseVal = atElse.CreateBitCast(elseVal, thenTy, "tern_cast");
        }

        PHINode* phi = Builder.CreatePHI(thenVal->getType(), 2, "tern_result");
        phi->addIncoming(thenVal, thenEndBB);
        phi->addIncoming(elseVal, elseEndBB);
        return phi;
    }

    if (auto sl = dynamic_cast<SliceNode*>(node)) {
        Value* objVal = handleExpression(sl->object.get());
        if (!objVal) return nullptr;

        Type* i32Ty    = Type::getInt32Ty(Context);   // GEP field indices
        Type* intTy    = Type::getInt64Ty(Context);   // Quirk Int (bounds, sizes)
        Type* i8PtrTy  = Type::getInt8PtrTy(Context);

        // Determine object type: String or List
        bool isListSlice = false;
        if (objVal->getType()->isPointerTy()) {
            Type* pointee = objVal->getType()->getPointerElementType();
            if (pointee->isStructTy()) {
                StringRef name = cast<StructType>(pointee)->getName();
                if (name.contains("List") || name == "List") isListSlice = true;
            }
        }
        // Also check if the sema type was List via the object expression type
        // (fallback: if object holds a List*, treat as list)

        Value* startVal = sl->start
            ? handleExpression(sl->start.get())
            : ConstantInt::get(intTy, 0);
        if (!startVal) return nullptr;
        if (!startVal->getType()->isIntegerTy(64))
            startVal = Builder.CreateIntCast(startVal, intTy, true);

        // Bytes slice (7.94.0): Bytes.slice(start, end), no end: to the end.
        if (StructTypes.count("Bytes") && objVal->getType() == PointerType::getUnqual(StructTypes["Bytes"])) {
            Value* endVal = ConstantInt::get(intTy, INT64_MAX);
            if (sl->end) {
                endVal = handleExpression(sl->end.get());
                if (!endVal) return nullptr;
                if (!endVal->getType()->isIntegerTy(64))
                    endVal = Builder.CreateIntCast(endVal, intTy, true);
            }
            FunctionCallee sliceFn = TheModule->getOrInsertFunction(
                "Core_Collections_Bytes_Bytes_slice", objVal->getType(), objVal->getType(), intTy, intTy);
            return Builder.CreateCall(sliceFn, {objVal, startVal, endVal}, "bytes_slice");
        }

        if (isListSlice) {
            // List slice: Core_Collections_List_List_slice(List*, start, end)
            // end==-1 is handled by passing size; use INT_MIN (-2147483648) as "no end"
            // Actually: just pass -1 and let runtime clamp (end<0 → end+=size → size-1).
            // Better: use the List size field. List struct: {void** data, int size, int cap}
            StructType* listTy = StructTypes.count("List") ? StructTypes["List"] : nullptr;
            Type* listPtrTy = listTy ? (Type*)PointerType::getUnqual(listTy) : i8PtrTy;
            if (objVal->getType() != listPtrTy)
                objVal = Builder.CreateBitCast(objVal, listPtrTy);

            Value* endVal;
            if (sl->end) {
                endVal = handleExpression(sl->end.get());
                if (!endVal) return nullptr;
                if (!endVal->getType()->isIntegerTy(64))
                    endVal = Builder.CreateIntCast(endVal, intTy, true);
            } else if (listTy) {
                // Load size field (index 1 in {void**, Int, Int})
                Value* sizePtr = Builder.CreateGEP(listTy, objVal,
                    {ConstantInt::get(i32Ty, 0), ConstantInt::get(i32Ty, 1)}, "list_sizeptr");
                endVal = Builder.CreateLoad(intTy, sizePtr, "list_size");
            } else {
                endVal = ConstantInt::getSigned(intTy, -1);
            }

            FunctionCallee sliceFn = TheModule->getOrInsertFunction(
                "Core_Collections_List_List_slice",
                listPtrTy, listPtrTy, intTy, intTy);
            return Builder.CreateCall(sliceFn, {objVal, startVal, endVal}, "list_slice");

        } else {
            // String slice: Core_String_String_substring(String*, start, end)
            StructType* strTy = StructTypes.count("String") ? StructTypes["String"] : nullptr;
            if (!strTy) strTy = StructType::create(Context, {i8PtrTy, intTy}, "String");
            Type* strPtrTy = PointerType::getUnqual(strTy);
            if (objVal->getType() != strPtrTy)
                objVal = Builder.CreateBitCast(objVal, strPtrTy);

            Value* endVal;
            if (sl->end) {
                endVal = handleExpression(sl->end.get());
                if (!endVal) return nullptr;
                if (!endVal->getType()->isIntegerTy(64))
                    endVal = Builder.CreateIntCast(endVal, intTy, true);
            } else {
                Value* lenPtr = Builder.CreateGEP(strTy, objVal,
                    {ConstantInt::get(i32Ty, 0), ConstantInt::get(i32Ty, 1)}, "str_lenptr");
                endVal = Builder.CreateLoad(intTy, lenPtr, "str_len");
            }

            FunctionCallee substringFn = TheModule->getOrInsertFunction(
                "Core_String_String_substring",
                strPtrTy, strPtrTy, intTy, intTy);
            return Builder.CreateCall(substringFn, {objVal, startVal, endVal}, "slice");
        }
    }

    return nullptr;
}
std::string LLVMCodegen::currentCodegenClass = "";