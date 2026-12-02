#pragma once
#include "llvm/IR/MDBuilder.h"
#include <set>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include <functional>
#include "ast.hpp"
#include "llvm/IR/IRBuilder.h"
#include "BoxInt.hpp"
#include "CoerceGen.hpp"

using namespace llvm;

class BuiltinGen;

class StructGen {
    LLVMContext& Context;
    Module* TheModule;
    IRBuilder<>& Builder;
    std::map<std::string, StructType*>& StructTypes;
    BuiltinGen* builtinGen;
    std::map<std::string, std::vector<std::string>> structLayouts;
    std::map<std::string, std::string> structInitMap;
    std::map<std::string, std::vector<std::string>>* structHierarchy = nullptr;
    std::map<std::string, int> typeIdMap;
   public:
    const std::map<std::string, int>& typeIds() const { return typeIdMap; }
   private:

    // Virtual-dispatch bookkeeping (v2.3.3 — merged from Codegen.cpp).
    // `vtableEligible`: structs that get an `__type_id` (i32) prepended
    //   as field 0 — needed for the type-switch in overridden-method
    //   dispatch. Excludes extern-init C-backed structs (String, List,
    //   Char, …) and Exception.
    // `overrideMap[parent][methodName] = [(childType, childTypeId), …]`:
    //   for each method on a vtable-eligible struct, the chain of
    //   ancestor types that also define it. The Codegen dispatch site
    //   walks this list and emits one `case <id>: call <Child>_method`
    //   per entry.
    std::set<std::string> vtableEligible;
    std::map<std::string,
        std::map<std::string,
            std::vector<std::pair<std::string,int>>>> overrideMap;

   public:
    StructGen(LLVMContext& ctx, Module* mod, IRBuilder<>& builder, std::map<std::string, StructType*>& structs)
        : Context(ctx), TheModule(mod), Builder(builder), StructTypes(structs), builtinGen(nullptr) {}

    void setBuiltinGen(BuiltinGen* bg) { builtinGen = bg; }
    void setHierarchy(std::map<std::string, std::vector<std::string>>* h) { structHierarchy = h; }

    // Returns PointerType::getUnqual(String struct), or i8* if String not yet defined.
    Type* getStringPtrType() {
        if (StructTypes.count("String"))
            return PointerType::getUnqual(StructTypes.at("String"));
        return Type::getInt8PtrTy(Context);
    }

    void registerStructLayout(const std::string& name, const std::vector<std::string>& fields) {
        structLayouts[name] = fields;
    }

    void registerStructInit(const std::string& structName, const std::string& llvmFuncName) {
        structInitMap[structName] = llvmFuncName;
    }

    void registerTypeId(const std::string& name, int id) { typeIdMap[name] = id; }
    int typeIdOf(const std::string& name) const {
        auto it = typeIdMap.find(name);
        return it == typeIdMap.end() ? -1 : it->second;
    }
    int  getTypeId(const std::string& name) const {
        auto it = typeIdMap.find(name);
        return it == typeIdMap.end() ? 0 : it->second;
    }

    // -- Virtual-dispatch state (v2.3.3). Codegen feeds entries via
    // the mutators below during its pre-scan passes; the dispatch
    // site at method-call time reads through the queries.
    void markVtableEligible(const std::string& name) { vtableEligible.insert(name); }
    // True when struct `name`'s layout (inherited fields included) has `field`.
    bool hasField(const std::string& name, const std::string& field) const {
        auto it = structLayouts.find(name);
        return it != structLayouts.end() &&
               std::find(it->second.begin(), it->second.end(), field) != it->second.end();
    }

    // Field names in GEP order (inherited included; "__type_id" first if any).
    const std::vector<std::string>* layoutOf(const std::string& name) const {
        auto it = structLayouts.find(name);
        return it == structLayouts.end() ? nullptr : &it->second;
    }

    bool isVtableEligible(const std::string& name) const {
        return vtableEligible.count(name) > 0;
    }
    void recordOverride(const std::string& parent, const std::string& method,
                        const std::string& child, int childTypeId) {
        overrideMap[parent][method].push_back({child, childTypeId});
    }
    // Returns nullptr if no overrides recorded for (parent, method).
    const std::vector<std::pair<std::string,int>>*
    getOverrides(const std::string& parent, const std::string& method) const {
        auto pIt = overrideMap.find(parent);
        if (pIt == overrideMap.end()) return nullptr;
        auto mIt = pIt->second.find(method);
        if (mIt == pIt->second.end()) return nullptr;
        return &mIt->second;
    }

    bool inheritsFrom(const std::string& typeName, const std::string& base) {
        if (typeName == base) return true;
        if (!structHierarchy || !structHierarchy->count(typeName)) return false;
        for (const auto& p : structHierarchy->at(typeName))
            if (inheritsFrom(p, base)) return true;
        return false;
    }

    Value* generateStrCall(Value* objPtr, const std::string& structName) {
        Function* strFunc = findStrFunction(structName);
        if (!strFunc) return nullptr;

        Type* expectedSelfType = strFunc->getFunctionType()->getParamType(0);
        Value* castedSelf = objPtr;
        if (castedSelf->getType() != expectedSelfType)
            castedSelf = Builder.CreateBitCast(castedSelf, expectedSelfType);

        return Builder.CreateCall(strFunc, {castedSelf}, "str_res");
    }

    // `__str` for a value whose static type is `structName`: the static
    // one, or — when subclasses define their own — a dispatcher on the
    // object's __type_id (so print / interpolation / .str() of a Base-typed
    // value holding a Leaf use Leaf's __str).
    Function* findStrFunction(const std::string& structName) {
        return virtualStr(structName, findStaticStrFunction(structName));
    }

    // `staticFn` (the __str resolved for static type `structName`), or a
    // `<structName>___str__vdispatch(self)` with the same signature that
    // switches on __type_id to each descendant's own __str.
    Function* virtualStr(const std::string& structName, Function* staticFn) {
        if (!staticFn || !isVtableEligible(structName) || !structHierarchy) return staticFn;
        if (staticFn->arg_size() != 1) return staticFn;
        std::vector<std::pair<int, Function*>> cases;
        for (const auto& [name, id] : typeIdMap) {
            if (name == structName || !inheritsFrom(name, structName)) continue;
            Function* f = findStaticStrFunction(name);
            if (f && f != staticFn && f->arg_size() == 1) cases.push_back({id, f});
        }
        if (cases.empty()) return staticFn;
        std::string thunkName = structName + "___str__vdispatch";
        if (Function* existing = TheModule->getFunction(thunkName)) return existing;

        LLVMContext& C = TheModule->getContext();
        FunctionType* ft = staticFn->getFunctionType();
        Function* th = Function::Create(ft, Function::InternalLinkage, thunkName, TheModule);
        IRBuilderBase::InsertPointGuard guard(Builder);
        BasicBlock* entry = BasicBlock::Create(C, "entry", th);
        BasicBlock* dflt = BasicBlock::Create(C, "static", th);
        Builder.SetInsertPoint(entry);
        Value* self = th->getArg(0);
        Value* tid = Builder.CreateLoad(Type::getInt32Ty(C),
            Builder.CreateBitCast(self, PointerType::getUnqual(Type::getInt32Ty(C))), "tid");
        SwitchInst* sw = Builder.CreateSwitch(tid, dflt, (unsigned)cases.size());
        Type* retTy = ft->getReturnType();
        for (const auto& [id, f] : cases) {
            BasicBlock* bb = BasicBlock::Create(C, "t" + std::to_string(id), th);
            sw->addCase(ConstantInt::get(Type::getInt32Ty(C), id), bb);
            Builder.SetInsertPoint(bb);
            Value* arg = self;
            Type* want = f->getFunctionType()->getParamType(0);
            if (arg->getType() != want) arg = Builder.CreateBitCast(arg, want);
            Value* r = Builder.CreateCall(f, {arg});
            if (r->getType() != retTy) {
                if (r->getType()->isPointerTy() && retTy->isPointerTy()) r = Builder.CreateBitCast(r, retTy);
                else { Builder.CreateBr(dflt); continue; }
            }
            Builder.CreateRet(r);
        }
        Builder.SetInsertPoint(dflt);
        Builder.CreateRet(Builder.CreateCall(staticFn, {self}));
        return th;
    }

    // The `__str` a struct (or its nearest ancestor) defines, or nullptr.
    Function* findStaticStrFunction(const std::string& structName) {
        std::string funcName = structName + "___str";
        Function* strFunc = TheModule->getFunction(funcName);
        if (!strFunc) {
            funcName = structName + "__str";
            strFunc = TheModule->getFunction(funcName);
        }
        // Endswith fallback: find any function whose name ends with "<Struct>___str"
        // e.g. Core_Collections_Tuple_Tuple___str found when searching "Tuple"
        if (!strFunc) {
            std::string suffix = structName + "___str";
            for (auto& F : *TheModule)
                if (F.getName().endswith(suffix)) { strFunc = &F; break; }
        }
        if (!strFunc) {
            std::string suffix = structName + "__str";
            for (auto& F : *TheModule)
                if (F.getName().endswith(suffix)) { strFunc = &F; break; }
        }

        if (!strFunc && structHierarchy && structHierarchy->count(structName)) {
            std::function<Function*(const std::string&)> searchHierarchy = [&](const std::string& currentType) -> Function* {
                if (structHierarchy->count(currentType)) {
                    for (const std::string& parentName : structHierarchy->at(currentType)) {
                        Function* foundFunc = TheModule->getFunction(parentName + "___str");
                        if (!foundFunc) foundFunc = TheModule->getFunction(parentName + "__str");
                        if (!foundFunc) {
                            std::string sfx = parentName + "___str";
                            for (auto& F : *TheModule)
                                if (F.getName().endswith(sfx)) { foundFunc = &F; break; }
                        }
                        if (foundFunc) return foundFunc;
                        foundFunc = searchHierarchy(parentName);
                        if (foundFunc) return foundFunc;
                    }
                }
                return nullptr;
            };
            strFunc = searchHierarchy(structName);
        }
        return strFunc;
    }

    // An Int stored in an untyped (i8*) slot, via boxIntToOpaque (inline
    // when it fits in 32 bits, else boxed; 0 → the shared boxed zero, so
    // a Map value 0 doesn't read back as null); a Bool as a boxed Bool.
    // Char keeps the plain inline encoding.
    Value* encodeUntypedInt(Value* v, Type* target) {
        // Bool (i1) too: boxIntToOpaque boxes it as a Bool — inline, `false`
        // would be the null pointer.
        if (v->getType()->isIntegerTy(64) || v->getType()->isIntegerTy(32) || v->getType()->isIntegerTy(1))
            return quirk::boxIntToOpaque(Context, TheModule, Builder, v, target);
        return Builder.CreateIntToPtr(v, target);
    }

    // A value stored in an untyped (i8*) container slot: Bool and Double
    // go in an Any box (an inline Bool false would be the null pointer;
    // a Double can't be bitcast to a pointer at all — `{"x": 2.5}` crashed
    // the compiler), Int via encodeUntypedInt, pointers bitcast.
    Value* toUntypedValue(Value* val) {
        Type* i8p = Type::getInt8PtrTy(Context);
        Type* i32 = Type::getInt32Ty(Context);
        if (val->getType()->isIntegerTy(1)) {
            FunctionCallee boxBool = TheModule->getOrInsertFunction("Core_Primitives_Any_box_bool", i8p, i32);
            return Builder.CreateCall(boxBool, {Builder.CreateZExt(val, i32)});
        }
        if (val->getType()->isDoubleTy()) {
            FunctionCallee boxDbl = TheModule->getOrInsertFunction("Core_Primitives_Any_box_double",
                i8p, Type::getDoubleTy(Context));
            return Builder.CreateCall(boxDbl, {val});
        }
        if (val->getType()->isIntegerTy()) return encodeUntypedInt(val, i8p);
        if (val->getType() != i8p && val->getType()->isPointerTy()) return Builder.CreateBitCast(val, i8p);
        return val;
    }

    // Runtime type id written into the object header (see QuirkHeader in
    // Runtime/types.h). Must match the runtime's QuirkTypeId values.
    enum : uint32_t {
        QT_STRING = 1, QT_LIST, QT_MAP, QT_SET, QT_TUPLE, QT_ANY, QT_CALLABLE,
        QT_QUEUE, QT_EXCEPTION, QT_ITERATOR, QT_TYPE, QT_FILE, QT_OTHER,
        QT_CSTR = 14,   // selfhost raw char* strings; never emitted here
        QT_BYTES = 16,
        QT_STRUCT_BASE = 100
    };
    uint32_t objectTypeId(const std::string& name) const {
        static const std::map<std::string, uint32_t> builtin = {
            {"String", QT_STRING}, {"List", QT_LIST}, {"Map", QT_MAP}, {"Set", QT_SET},
            {"Tuple", QT_TUPLE}, {"Any", QT_ANY}, {"Callable", QT_CALLABLE},
            {"Queue", QT_QUEUE}, {"Type", QT_TYPE}, {"File", QT_FILE}, {"Bytes", QT_BYTES}};
        auto b = builtin.find(name);
        if (b != builtin.end()) return b->second;
        auto t = typeIdMap.find(name);
        return QT_STRUCT_BASE + (t != typeIdMap.end() ? (uint32_t)t->second : 0u);
    }
    // `quirk_alloc(type_id, size)`: zeroed GC memory behind an 8-byte header.
    Value* emitQuirkAlloc(uint32_t typeId, Value* size) {
        FunctionCallee allocFn = TheModule->getOrInsertFunction("quirk_alloc",
            FunctionType::get(Type::getInt8PtrTy(Context),
                              {Type::getInt32Ty(Context), Type::getInt64Ty(Context)}, false));
        return Builder.CreateCall(allocFn, {ConstantInt::get(Type::getInt32Ty(Context), typeId), size});
    }

    // `cls` is `base` or (transitively) derives from it.
    bool inheritsFrom(const std::string& cls, const std::string& base) const {
        if (cls == base) return true;
        if (!structHierarchy || !structHierarchy->count(cls)) return false;
        for (const auto& p : structHierarchy->at(cls))
            if (inheritsFrom(p, base)) return true;
        return false;
    }

    // The __init that constructing `name` runs: its own, or the nearest
    // ancestor's. nullptr when no struct in the chain declares one.
    Function* findInitFunction(const std::string& name) {
        Function* f = nullptr;
        if (structInitMap.count(name)) f = TheModule->getFunction(structInitMap.at(name));
        if (!f) f = TheModule->getFunction(name + "__init");
        if (f) return f;
        if (!structHierarchy || !structHierarchy->count(name)) return nullptr;
        for (const std::string& parentName : structHierarchy->at(name))
            if (Function* pf = findInitFunction(parentName)) return pf;
        return nullptr;
    }

    Value* allocateAndInit(const std::string& name, std::vector<Value*> args) {
        if (!StructTypes.count(name)) {
            std::cerr << "Error: Unknown struct " << name << std::endl;
            return nullptr;
        }

        StructType* st = StructTypes[name];

        if (st->isOpaque()) {
            std::cerr << "[StructGen] Warning: cannot allocate opaque struct '" << name << "'" << std::endl;
            return nullptr;
        }

        const auto& DL = TheModule->getDataLayout();
        uint64_t sizeBytes = DL.getTypeAllocSize(st);
        if (sizeBytes == 0) sizeBytes = 1;
        Value* allocSize = ConstantInt::get(Type::getInt64Ty(Context), sizeBytes);

        Value* rawPtr = emitQuirkAlloc(objectTypeId(name), allocSize);
        Value* objPtr = Builder.CreateBitCast(rawPtr, PointerType::getUnqual(st));

        Function* initFunc = TheModule->getFunction(structInitMap.count(name) ? structInitMap.at(name) : name + "__init");
        if (!initFunc && structInitMap.count(name)) initFunc = TheModule->getFunction(name + "__init");
        const bool ownInit = initFunc != nullptr;
        if (!initFunc) initFunc = findInitFunction(name);

        if (initFunc) {
            std::vector<Value*> initArgs;

            Type* expectedSelfType = initFunc->getFunctionType()->getParamType(0);
            Value* castedSelf = objPtr;
            if (castedSelf->getType() != expectedSelfType)
                castedSelf = Builder.CreateBitCast(castedSelf, expectedSelfType);
            initArgs.push_back(castedSelf);

            for (size_t i = 0; i < args.size(); i++) {
                Value* argVal = args[i];
                if (i + 1 < initFunc->arg_size()) {
                    Type* expectedType = initFunc->getFunctionType()->getParamType(i + 1);
                    // All coercion cases live in CoerceGen; see the
                    // header for the full case table (bug fixes here
                    // used to require touching 6 different sites).
                    argVal = quirk::coerceToType(argVal, expectedType, Context, Builder, TheModule);
                }
                initArgs.push_back(argVal);
            }
            Builder.CreateCall(initFunc, initArgs);

            // An exception's `type` (what `catch (e: T)` compares) is stamped
            // at the end of each class's own __init. One without its own
            // __init (`struct NotFound : Exception {}`) runs the parent's,
            // which stamped the *parent's* name — so `catch (e: NotFound)`
            // never matched. Stamp the constructed class's name here.
            if (!ownInit && StructTypes.count("Exception") && StructTypes.count("String")
                && inheritsFrom(name, "Exception")) {
                Value* excPtr = Builder.CreateBitCast(objPtr, PointerType::getUnqual(StructTypes["Exception"]));
                Value* typeFieldPtr = Builder.CreateStructGEP(StructTypes["Exception"], excPtr, 0);
                Value* nameStr = allocateAndInit("String", {Builder.CreateGlobalStringPtr(name)});
                Builder.CreateStore(nameStr, typeFieldPtr);
            }

            // Store __type_id for virtual dispatch (field 0 of vtable-eligible structs)
            if (typeIdMap.count(name) && structLayouts.count(name)) {
                const auto& layout = structLayouts[name];
                if (!layout.empty() && layout[0] == "__type_id") {
                    Value* tidPtr = Builder.CreateStructGEP(st, objPtr, 0, "tid_gep");
                    Builder.CreateStore(
                        ConstantInt::get(Type::getInt32Ty(Context), typeIdMap[name]), tidPtr);
                }
            }

            // ISerializable registration
            if (structHierarchy && structHierarchy->count(name)) {
                bool isSerializable = false;
                for (const auto& parent : structHierarchy->at(name)) {
                    if (parent == "ISerializable") { isSerializable = true; break; }
                }
                if (!isSerializable) {
                    for (const auto& parent : structHierarchy->at(name)) {
                        if (structHierarchy->count(parent)) {
                            for (const auto& gp : structHierarchy->at(parent)) {
                                if (gp == "ISerializable") { isSerializable = true; break; }
                            }
                        }
                    }
                }
                if (isSerializable) {
                    Function* toJsonFn = TheModule->getFunction(name + "_to_json");
                    if (toJsonFn) {
                        Function* regFn = TheModule->getFunction("Quirk_register_serializable");
                        if (!regFn) {
                            FunctionType* ft = FunctionType::get(
                                Type::getVoidTy(Context),
                                {Type::getInt8PtrTy(Context), Type::getInt8PtrTy(Context)},
                                false);
                            regFn = Function::Create(ft, Function::ExternalLinkage,
                                "Quirk_register_serializable", TheModule);
                        }
                        Value* selfI8 = Builder.CreateBitCast(objPtr, Type::getInt8PtrTy(Context));
                        Value* fnI8   = Builder.CreateBitCast(toJsonFn, Type::getInt8PtrTy(Context));
                        Builder.CreateCall(regFn, {selfI8, fnI8});
                    }
                }
            }
        } else {
            // No __init found — directly GEP-assign each field (normal path for plain user-defined structs).
            // For vtable-eligible structs __type_id is field 0; skip it here and store below.
            bool hasTypeId = typeIdMap.count(name) && structLayouts.count(name) &&
                             !structLayouts[name].empty() && structLayouts[name][0] == "__type_id";
            int idx = hasTypeId ? 1 : 0;
            for (auto val : args) {
                if (idx >= (int)st->getNumElements()) break;
                Value* fieldPtr = Builder.CreateStructGEP(st, objPtr, idx++);
                Type* expectedType = fieldPtr->getType()->getPointerElementType();
                // Same coercion cases as the __init arg path — routed
                // through CoerceGen so bug fixes land in one place.
                val = quirk::coerceToType(val, expectedType, Context, Builder, TheModule);
                Builder.CreateStore(val, fieldPtr);
            }
            // Store __type_id for fallback path as well
            if (hasTypeId) {
                Value* tidPtr = Builder.CreateStructGEP(st, objPtr, 0, "tid_gep");
                Builder.CreateStore(
                    ConstantInt::get(Type::getInt32Ty(Context), typeIdMap[name]), tidPtr);
            }
        }
        return objPtr;
    }

    Value* generateConstructor(ConstructorNode* node, std::function<Value*(Node*)> exprHandler) {
        std::vector<Value*> args;
        for (auto& arg : node->args) args.push_back(exprHandler(arg.value.get()));
        return allocateAndInit(node->structName, args);
    }

    // The core types: their methods are the runtime's (C), which take a
    // null `self` themselves (a missing String is ""), so they're not guarded.
    static bool isCoreType(const std::string& n) {
        static const std::set<std::string> core = {
            "String", "List", "Map", "Set", "Queue", "Bytes", "Tuple", "Any", "Int", "Double", "Float", "Bool",
            "Callable", "Task", "File", "Exception", "Option", "Result"};
        return core.count(n) > 0;
    }

    // The struct name `objPtr` points to ("" when it isn't a struct pointer).
    std::string structNameOf(Value* objPtr) {
        if (!objPtr || !objPtr->getType()->isPointerTy()) return "";
        Type* el = objPtr->getType()->getPointerElementType();
        if (!el->isStructTy() || cast<StructType>(el)->isLiteral()) return "";
        std::string n = cast<StructType>(el)->getName().str();
        if (n.find("struct.") == 0) n = n.substr(7);
        return n;
    }

    // When `objPtr` (a struct the program defines) is null at run time, throw
    // NullError("can't <what>: the <Type> is null") instead of reading through
    // it (a SIGSEGV that took the program down). `what` is "call 'T.m()'",
    // "read 'T.f'"... The null branch is marked unlikely: the check is a
    // compare and a not-taken branch.
    void guardNotNull(Value* objPtr, const std::string& what) {
        std::string sName = structNameOf(objPtr);
        if (sName.empty() || isCoreType(sName) || !structLayouts.count(sName)) return;
        if (isa<Constant>(objPtr) && !isa<ConstantPointerNull>(objPtr)) return;
        if (isa<AllocaInst>(objPtr)) return;
        Function* fn = Builder.GetInsertBlock()->getParent();
        BasicBlock* nullBB = BasicBlock::Create(Context, "null_recv", fn);
        BasicBlock* okBB = BasicBlock::Create(Context, "recv_ok", fn);
        MDBuilder md(Context);
        Builder.CreateCondBr(Builder.CreateIsNull(objPtr, "recv_is_null"), nullBB, okBB, md.createBranchWeights(1, 1 << 20));
        Builder.SetInsertPoint(nullBB);
        Type* i8p = Type::getInt8PtrTy(Context);
        FunctionCallee thrower = TheModule->getOrInsertFunction("quirk_throw_exception", Type::getVoidTy(Context), i8p, i8p);
        std::string shown = sName;
        size_t cut = shown.find("_in_");                 // (a colliding name: `Item_in_module`)
        if (cut != std::string::npos) shown = shown.substr(0, cut);
        Builder.CreateCall(thrower, {Builder.CreateGlobalStringPtr("NullError"),
                                     Builder.CreateGlobalStringPtr("can't " + what + ": the " + shown + " is null")});
        Builder.CreateUnreachable();
        Builder.SetInsertPoint(okBB);
    }

    Value* generateMemberAccess(Value* objPtr, const std::string& memberName) {
        // __len magic: .length on a struct that defines __len calls it
        if (memberName == "length" && objPtr && objPtr->getType()->isPointerTy()) {
            Type* elTy = objPtr->getType()->getPointerElementType();
            if (elTy->isStructTy()) {
                std::string sName = cast<StructType>(elTy)->getName().str();
                if (sName.find("struct.") == 0) sName = sName.substr(7);
                Function* lenFunc = TheModule->getFunction(sName + "___len");
                if (!lenFunc) {
                    std::string suffix = sName + "___len";
                    for (auto& F : *TheModule)
                        if (F.getName().endswith(suffix)) { lenFunc = &F; break; }
                }
                if (lenFunc) return Builder.CreateCall(lenFunc, {objPtr}, "obj_len");
            }
        }

        Value* ptr = getMemberPtr(objPtr, memberName);
        if (!ptr) return nullptr;
        return Builder.CreateLoad(ptr->getType()->getPointerElementType(), ptr);
    }

    Value* getMemberPtr(Value* objPtr, const std::string& memberName) {
        if (!objPtr || !objPtr->getType()->isPointerTy() ||
            !objPtr->getType()->getPointerElementType()->isStructTy())
            return nullptr;

        StructType* st = cast<StructType>(objPtr->getType()->getPointerElementType());
        std::string structName = st->getName().str();
        if (structName.find("struct.") == 0) structName = structName.substr(7);

        std::string matchedName = "";
        if (structLayouts.count(structName)) {
            matchedName = structName;
        } else {
            for (auto const& [key, val] : structLayouts) {
                if (structName.find(key) == 0) {
                    matchedName = key;
                    break;
                }
            }
        }

        if (matchedName.empty()) return nullptr;

        int index = -1;
        const auto& fields = structLayouts[matchedName];
        for (size_t i = 0; i < fields.size(); i++) {
            if (fields[i] == memberName) {
                index = i;
                break;
            }
        }

        if (index == -1) return nullptr;
        return Builder.CreateStructGEP(st, objPtr, index);
    }

    Value* generateTupleLiteral(TupleLiteralNode* node, std::function<Value*(Node*)> exprHandler,
                                std::function<Value*(Value*)> boxHandler) {
        if (!StructTypes.count("Tuple")) return nullptr;
        int count = (int)node->elements.size();

        // Declare quirk_tuple_new if not yet in module
        Function* newFn = TheModule->getFunction("quirk_tuple_new");
        if (!newFn) {
            Type* retTy = PointerType::getUnqual(StructTypes["Tuple"]);
            FunctionType* ft = FunctionType::get(retTy, {Type::getInt32Ty(Context)}, false);
            newFn = Function::Create(ft, Function::ExternalLinkage, "quirk_tuple_new", TheModule);
        }
        Function* setFn = TheModule->getFunction("quirk_tuple_set");
        if (!setFn) {
            Type* tuplePtrTy = PointerType::getUnqual(StructTypes["Tuple"]);
            FunctionType* ft = FunctionType::get(Type::getVoidTy(Context),
                {tuplePtrTy, Type::getInt32Ty(Context), Type::getInt8PtrTy(Context)}, false);
            setFn = Function::Create(ft, Function::ExternalLinkage, "quirk_tuple_set", TheModule);
        }

        Value* tupleObj = Builder.CreateCall(newFn, {ConstantInt::get(Type::getInt32Ty(Context), count)});
        Type* voidPtr = Type::getInt8PtrTy(Context);
        for (int i = 0; i < count; i++) {
            Value* elem = exprHandler(node->elements[i].get());
            Value* boxed = boxHandler(elem);
            if (boxed->getType() != voidPtr) boxed = Builder.CreateBitCast(boxed, voidPtr);
            Builder.CreateCall(setFn, {tupleObj, ConstantInt::get(Type::getInt32Ty(Context), i), boxed});
        }
        return tupleObj;
    }

    Value* generateListLiteral(ListLiteralNode* node, std::function<Value*(Node*)> exprHandler) {
        std::vector<Value*> values;
        for (auto& elem : node->elements) values.push_back(exprHandler(elem.get()));
        return createListFromValues(values);
    }

    Value* createListFromValues(std::vector<Value*> values) {
        if (!StructTypes.count("List")) return nullptr;

        Type* voidPtr = Type::getInt8PtrTy(Context);
        uint64_t bufSize = values.empty() ? 8 : values.size() * 8;
        Value* size = ConstantInt::get(Type::getInt64Ty(Context), bufSize);

        FunctionCallee mallocFunc = TheModule->getOrInsertFunction("GC_malloc",
            FunctionType::get(Type::getInt8PtrTy(Context), {Type::getInt64Ty(Context)}, false));

        Value* buffer = Builder.CreateCall(mallocFunc, {size});
        Value* bufferPtr = Builder.CreateBitCast(buffer, PointerType::getUnqual(voidPtr));

        for (size_t i = 0; i < values.size(); i++) {
            Value* slot = Builder.CreateGEP(voidPtr, bufferPtr, ConstantInt::get(Type::getInt32Ty(Context), i));
            Value* v = values[i];
            if (v->getType()->isIntegerTy(1)) {
                // i1 Bool → Any tag (matches boxToVoidPtr / emitBox).
                // Checked BEFORE the wider `isIntegerTy()` since i1
                // satisfies both — without this ordering Bool list
                // elements would render as `1` / `0` via the int
                // inline-tag path instead of `true` / `false`.
                Value* ext = Builder.CreateZExt(v, Type::getInt32Ty(Context));
                Function* box = TheModule->getFunction("Core_Primitives_Any_box_bool");
                if (!box) {
                    FunctionType* ft = FunctionType::get(
                        voidPtr, {Type::getInt32Ty(Context)}, false);
                    box = Function::Create(ft, Function::ExternalLinkage,
                                           "Core_Primitives_Any_box_bool", TheModule);
                }
                Value* boxed = Builder.CreateCall(box, {ext}, "list_bool_box");
                v = (boxed->getType() == voidPtr)
                    ? boxed
                    : Builder.CreateBitCast(boxed, voidPtr);
            }
            else if (v->getType()->isIntegerTy()) {
                // Inline-tag the Int into the i8* slot — but route
                // 0 through the heap helper (same BoxInt rationale
                // as elsewhere: IntToPtr(0) → null sentinel).
                v = quirk::boxIntToOpaque(Context, TheModule, Builder, v, voidPtr);
            }
            else if (v->getType()->isDoubleTy()) {
                // `[1.5, 2.5]` used to fall through to a raw bitcast
                // of `double` → `i8*`, which LLVM rejects (size and
                // class mismatch). Route through
                // `Core_Primitives_Any_box_double` so the element
                // carries an ANY_DOUBLE tag readable by every
                // `quirk_opaque_to_*` decoder.
                Function* box = TheModule->getFunction("Core_Primitives_Any_box_double");
                if (!box) {
                    FunctionType* ft = FunctionType::get(
                        voidPtr, {Type::getDoubleTy(Context)}, false);
                    box = Function::Create(ft, Function::ExternalLinkage,
                                           "Core_Primitives_Any_box_double", TheModule);
                }
                Value* boxed = Builder.CreateCall(box, {v}, "list_dbl_box");
                // The existing forward-decl in BuiltinGen returns
                // `Any*` while we want `i8*` for the list slot;
                // bitcast to keep the store typed right.
                v = (boxed->getType() == voidPtr)
                    ? boxed
                    : Builder.CreateBitCast(boxed, voidPtr);
            }
            else if (v->getType() != voidPtr) v = Builder.CreateBitCast(v, voidPtr);
            Builder.CreateStore(v, slot);
        }

        std::vector<Value*> listArgs;
        int cap = values.empty() ? 1 : values.size();
        Value* listObj = allocateAndInit("List", listArgs);

        Value* dataPtr = Builder.CreateStructGEP(StructTypes["List"], listObj, 0);
        Builder.CreateStore(buffer, dataPtr);

        // _size / _capacity are Int fields (see typing List).
        Type* intTy = StructTypes["List"]->getElementType(1);
        Value* lenPtr = Builder.CreateStructGEP(StructTypes["List"], listObj, 1);
        Builder.CreateStore(ConstantInt::get(intTy, values.size()), lenPtr);

        Value* capPtr = Builder.CreateStructGEP(StructTypes["List"], listObj, 2);
        Builder.CreateStore(ConstantInt::get(intTy, cap), capPtr);

        return listObj;
    }

    Value* generateSetLiteral(SetLiteralNode* node, std::function<Value*(Node*)> exprHandler) {
        std::vector<Value*> emptyArgs;
        Value* setObj = allocateAndInit("Set", emptyArgs);
        if (!setObj) return nullptr;

        Function* addFunc = TheModule->getFunction("Core_Collections_Set_Set_add");
        if (!addFunc) return setObj;

        Type* i8PtrTy = Type::getInt8PtrTy(Context);
        for (auto& elem : node->elements) {
            Value* v = exprHandler(elem.get());
            if (!v) continue;
            if (v->getType()->isIntegerTy()) v = encodeUntypedInt(v, i8PtrTy);
            else if (v->getType()->isPointerTy() && v->getType() != i8PtrTy) v = Builder.CreateBitCast(v, i8PtrTy);
            Builder.CreateCall(addFunc, {setObj, v});
        }
        return setObj;
    }

    Value* generateMapLiteral(MapLiteralNode* node, std::function<Value*(Node*)> exprHandler) {
        std::vector<Value*> emptyArgs;
        Value* mapObj = allocateAndInit("Map", emptyArgs);
        if (!mapObj) return nullptr;

        Function* putFunc = TheModule->getFunction("Core_Collections_Map_Map_put");
        if (!putFunc) return mapObj;

        for (auto& pair : node->elements) {
            Value* key = exprHandler(pair.first.get());
            Value* val = exprHandler(pair.second.get());

            if (key->getType()->isPointerTy() &&
                key->getType()->getPointerElementType()->isIntegerTy(8)) {
                std::vector<Value*> args = {key};
                key = allocateAndInit("String", args);
            }

            Builder.CreateCall(putFunc, {mapObj, key, toUntypedValue(val)});
        }
        return mapObj;
    }
};
