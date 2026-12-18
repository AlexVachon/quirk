#pragma once
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Module.h"
#include "CoerceGen.hpp"
#include <map>
#include <set>
#include <iostream>

using namespace llvm;

class VariableGen {
    LLVMContext& Context;
    IRBuilder<>& Builder;
    // The active LLVM Module. Used by emitDebugRegister and by the
    // nonlocal-cell box helper (which calls into Core_Primitives_Any_*
    // box functions). Set via setDebugMode (legacy name; sets the
    // module unconditionally, regardless of `debugMode`).
    bool debugMode = false;
    Module* TheModule = nullptr;

    // Emit Debug_register_local(name, &slot, type_tag). type_tag matches
    // the enum in libs/debug.c — small int, see DBG_TAG_* there.
    void emitDebugRegister(const std::string& name, Value* slot) {
        if (!debugMode || !TheModule) return;
        if (!slot || !slot->getType()->isPointerTy()) return;
        Type* elTy = slot->getType()->getPointerElementType();
        int tag = 5;  // 5 = OPAQUE / unknown — printed via quirk_opaque_to_string
        if (elTy->isIntegerTy(1))        tag = 4;  // BOOL
        else if (elTy->isIntegerTy(32))  tag = 0;  // INT
        else if (elTy->isIntegerTy(64))  tag = 1;  // INT64
        else if (elTy->isDoubleTy())     tag = 2;  // DOUBLE
        else if (elTy->isPointerTy())    tag = 3;  // POINTER (String*/Any*/etc.)
        FunctionCallee reg = TheModule->getOrInsertFunction(
            "Debug_register_local",
            Type::getVoidTy(Context),
            Type::getInt8PtrTy(Context),  // name
            Type::getInt8PtrTy(Context),  // address
            Type::getInt32Ty(Context));   // type_tag
        Value* nameStr = Builder.CreateGlobalStringPtr(name);
        Value* slotI8  = Builder.CreateBitCast(slot, Type::getInt8PtrTy(Context));
        Builder.CreateCall(reg,
            {nameStr, slotI8, ConstantInt::get(Type::getInt32Ty(Context), tag)});
    }

    // The Symbol Table: Maps variable name -> Stack Slot (AllocaInst*)
    std::map<std::string, Value*> NamedValues;

    // Variables captured as mutable heap cells for nonlocal/closure sharing.
    // Maps name -> the alloca slot that stores the i8* GC cell pointer.
    // The cell itself is a GC_malloc(8) block holding one i8* value.
    std::set<std::string> nonlocalVars;

    // Module-level mutable state. Survives `clear()` between functions so
    // every function in the module can see the same storage. Maps name →
    // the LLVM GlobalVariable, which is treated like a pointer-to-slot
    // analogous to the per-function allocas in NamedValues.
    std::map<std::string, GlobalVariable*> globalVars;
    // The same, by "file\nname": a module's own globals before another
    // module's of the same name (two modules' `_PAD := 8` / `_PROG := ...`
    // were one variable — the last registered — for both).
    std::map<std::string, GlobalVariable*> fileGlobals;

    // The global `name` seen from `currentFile`: its own module's, else
    // the one registered last under that name (an imported one).
    GlobalVariable* findGlobal(const std::string& name) const {
        if (!currentFile.empty()) {
            auto f = fileGlobals.find(currentFile + "\n" + name);
            if (f != fileGlobals.end()) return f->second;
        }
        auto it = globalVars.find(name);
        return it == globalVars.end() ? nullptr : it->second;
    }

   public:
    // The source file whose code is being compiled (Codegen sets it): its
    // module's globals are the ones its names mean.
    std::string currentFile;

    VariableGen(LLVMContext& ctx, IRBuilder<>& build)
        : Context(ctx), Builder(build) {}

    void setDebugMode(bool d, Module* m) { debugMode = d; TheModule = m; }

    // Box a value for storage in a nonlocal heap cell. Pointers go in
    // as-is (after a bitcast to i8*). Integers/Doubles/Bools allocate
    // a `Core_Primitives_Any_box_*` wrapper so the cell pointer is
    // never NULL — without this, `Int 0` and `Bool false` would round-
    // trip through the cell as the null pointer and `quirk_opaque_to_
    // string` would stringify them as "null". The companion unboxers
    // are MathGen's arithmetic auto-unbox and Codegen's call-arg
    // auto-unbox; both now route through `quirk_opaque_to_int`/
    // `quirk_opaque_to_double` which transparently handle both the
    // Any* and the legacy tagged-int encoding.
    Value* boxForNonlocalCell(Value* val) {
        Type* i8p = Type::getInt8PtrTy(Context);
        if (!val || val->getType()->isVoidTy())
            return ConstantPointerNull::get(cast<PointerType>(i8p));
        if (val->getType()->isPointerTy())
            return Builder.CreateBitCast(val, i8p);
        if (!TheModule) {
            // Module not yet bound — fall back to the lossy encoding.
            // Should not happen in practice; setDebugMode is called
            // immediately after construction.
            if (val->getType()->isIntegerTy())
                return Builder.CreateIntToPtr(val, i8p);
            if (val->getType()->isDoubleTy()) {
                Value* asInt = Builder.CreateBitCast(val, Type::getInt64Ty(Context));
                return Builder.CreateIntToPtr(asInt, i8p);
            }
            return Builder.CreateBitCast(val, i8p);
        }
        Type* i32 = Type::getInt32Ty(Context);
        if (val->getType()->isIntegerTy(1)) {
            FunctionCallee boxBool = TheModule->getOrInsertFunction(
                "Core_Primitives_Any_box_bool", i8p, i32);
            Value* ext = Builder.CreateZExt(val, i32);
            return Builder.CreateCall(boxBool, {ext});
        }
        if (val->getType()->isIntegerTy()) {
            Type* i64 = Type::getInt64Ty(Context);
            FunctionCallee boxInt = TheModule->getOrInsertFunction(
                "Core_Primitives_Any_box_int", i8p, i64);
            return Builder.CreateCall(boxInt, {Builder.CreateSExtOrTrunc(val, i64)});
        }
        if (val->getType()->isDoubleTy()) {
            FunctionCallee boxDbl = TheModule->getOrInsertFunction(
                "Core_Primitives_Any_box_double", i8p, Type::getDoubleTy(Context));
            return Builder.CreateCall(boxDbl, {val});
        }
        return Builder.CreateBitCast(val, i8p);
    }

    // In-place String append (`s = s + e`): per variable, an i32 flag that
    // is 1 only while the variable holds the sole reference to its String
    // (see quirk_str_append). Every read or write of the variable outside
    // the append itself clears it.
    std::map<std::string, AllocaInst*> ownedLocal;
    std::map<std::string, GlobalVariable*> ownedGlobal;
    bool suppressOwnedClear = false;
    void clearOwned(const std::string& name, bool local) {
        if (suppressOwnedClear) return;
        Type* i32 = Type::getInt32Ty(Context);
        if (local) {
            auto it = ownedLocal.find(name);
            // Only from the flag's own function (a lambda body is another).
            if (it != ownedLocal.end() && Builder.GetInsertBlock() &&
                it->second->getFunction() == Builder.GetInsertBlock()->getParent())
                Builder.CreateStore(ConstantInt::get(i32, 0), it->second);
        } else {
            auto it = ownedGlobal.find(name);
            if (it != ownedGlobal.end() && Builder.GetInsertBlock())
                Builder.CreateStore(ConstantInt::get(i32, 0), it->second);
        }
    }

    void clear() {
        NamedValues.clear();
        nonlocalVars.clear();
        ownedLocal.clear();
        // globalVars intentionally preserved — it's module-scoped state.
    }

    // Register a top-level variable backed by an LLVM GlobalVariable.
    // Reads/writes from any function will route through this storage.
    void defineGlobal(const std::string& name, GlobalVariable* gv) {
        globalVars[name] = gv;
        if (!currentFile.empty()) fileGlobals[currentFile + "\n" + name] = gv;
    }
    bool isLocal(const std::string& name) const {
        return NamedValues.count(name) > 0;
    }
    bool isGlobal(const std::string& name) const {
        return findGlobal(name) != nullptr;
    }
    GlobalVariable* getGlobal(const std::string& name) const {
        return findGlobal(name);
    }
    // True if the current file's module has a global `name` of its own.
    bool hasOwnGlobal(const std::string& name) const {
        return !currentFile.empty() && fileGlobals.count(currentFile + "\n" + name) > 0;
    }

    // Register a function argument (e.g., 'self', 'x')
    void defineArgument(const std::string& name, Value* val) {
        Function* TheFunction = Builder.GetInsertBlock()->getParent();
        IRBuilder<> TmpB(&TheFunction->getEntryBlock(),
                         TheFunction->getEntryBlock().begin());
        Value* slot = TmpB.CreateAlloca(val->getType(), nullptr, name);
        Builder.CreateStore(val, slot);
        NamedValues[name] = slot;
        emitDebugRegister(name, slot);
    }

    // Handle 'x := 10'
    void defineLocalVariable(const std::string& name, Value* val) {
        clearOwned(name, true);   // a new value: nobody's proven it unique yet
        if (NamedValues.count(name)) {
            Value* existingSlot = NamedValues[name];
            if (existingSlot->getType()->getPointerElementType() == val->getType()) {
                Builder.CreateStore(val, existingSlot);
                return;
            }
        }

        Function* TheFunction = Builder.GetInsertBlock()->getParent();
        IRBuilder<> TmpB(&TheFunction->getEntryBlock(),
                         TheFunction->getEntryBlock().begin());

        Value* slot = TmpB.CreateAlloca(val->getType(), nullptr, name);
        Builder.CreateStore(val, slot);
        NamedValues[name] = slot;
        emitDebugRegister(name, slot);
    }

    // Handle 'x = 20' (Reassignment)
    void updateLocalVariable(const std::string& name, Value* val) {
        // Local wins over global (v3.22.0). A function body that does
        // `n := 0` then `n = n + 1` should keep `n` in its own stack
        // slot; without this guard the second assignment falls
        // through to the global lookup below and writes an Int into
        // a top-level String-typed `n := "alex"` slot — same bug
        // shape v3.13.0 fixed for `:=` declarations, just on the
        // reassign side.
        if (NamedValues.count(name)) {
            // Fall through to the standard local-update path below
            // (handled after both the global and nonlocal branches).
        }
        // Module-level global: write through the GlobalVariable. Check
        // after locals so a local shadow takes precedence, but before
        // nonlocal cell handling.
        else if (GlobalVariable* gv = findGlobal(name)) {
            clearOwned(name, false);
            Type* gvTy = gv->getValueType();
            if (val->getType() != gvTy) {
                if (val->getType()->isPointerTy() && gvTy->isPointerTy()) {
                    val = Builder.CreateBitCast(val, gvTy, name + "_gcast");
                }
            }
            Builder.CreateStore(val, gv);
            return;
        }

        // Nonlocal: store through the heap cell
        if (nonlocalVars.count(name)) {
            Value* slot = NamedValues[name];
            // slot stores an i8* (the cell address)
            Value* cellPtr = Builder.CreateLoad(Type::getInt8PtrTy(Context), slot, name + "_cell_ptr");
            // cast cell pointer to i8** so we can store an i8* through it
            Value* cellI8pp = Builder.CreateBitCast(cellPtr,
                PointerType::getUnqual(Type::getInt8PtrTy(Context)), name + "_cell_i8pp");
            Value* boxed = boxForNonlocalCell(val);
            Builder.CreateStore(boxed, cellI8pp);
            return;
        }

        if (NamedValues.find(name) == NamedValues.end()) {
            defineLocalVariable(name, val);
            return;
        }
        Value* slot = NamedValues[name];
        clearOwned(name, true);
        // Convert to the slot's type: `arr = root.get(name)` with `arr: List`
        // stored the untyped i8* straight into the List* slot — invalid IR
        // that only the optimiser's dead-store removal ever hid, so -O0 /
        // --debug failed on any program importing toml.
        if (auto* a = dyn_cast<AllocaInst>(slot))
            if (val->getType() != a->getAllocatedType())
                val = quirk::coerceToType(val, a->getAllocatedType(), Context, Builder, TheModule);
        Builder.CreateStore(val, slot);
    }

    Value* resolveVariable(const std::string& name) {
        // Locals win over globals — a function parameter named `x` shadows
        // a module global `x`. Same precedence as most languages.
        if (NamedValues.find(name) == NamedValues.end()) {
            // Fall back to the module-level slot if there's one.
            if (GlobalVariable* gv = findGlobal(name)) {
                clearOwned(name, false);
                return Builder.CreateLoad(gv->getValueType(), gv, name.c_str());
            }
            return nullptr;
        }

        Value* slot = NamedValues[name];
        clearOwned(name, true);

        // Nonlocal: double-load through cell pointer
        if (nonlocalVars.count(name)) {
            // slot stores i8* (the cell address)
            Value* cellPtr = Builder.CreateLoad(Type::getInt8PtrTy(Context), slot, name + "_cell_ptr");
            // cell is an i8* block; reinterpret as i8** to load the stored i8*
            Value* cellI8pp = Builder.CreateBitCast(cellPtr,
                PointerType::getUnqual(Type::getInt8PtrTy(Context)));
            return Builder.CreateLoad(Type::getInt8PtrTy(Context), cellI8pp, name);
        }

        if (slot->getType()->isPointerTy()) {
            return Builder.CreateLoad(slot->getType()->getPointerElementType(),
                                      slot, name.c_str());
        }

        return slot;
    }

    bool exists(const std::string& name) {
        return NamedValues.count(name) || findGlobal(name) != nullptr;
    }
    // True iff `name` is a local in the current function (an alloca,
    // a parameter slot, or a captured nonlocal cell). Doesn't consult
    // globalVars. Lets the var-decl codegen distinguish "this name is
    // already a local — update it" from "this name only exists as a
    // global — declare a fresh local that shadows the global." Without
    // the distinction, a top-level `n := "alex"` made stdlib methods
    // (e.g. `List.sort` with its internal `n := self.length()`) write
    // a String*-typed Int through the user's `n` global, producing an
    // ICmp type mismatch the LLVM verifier catches.
    bool hasLocal(const std::string& name) const {
        return NamedValues.count(name) > 0;
    }
    // A local's stack slot (an alloca), or nullptr.
    Value* localSlot(const std::string& name) const {
        auto it = NamedValues.find(name);
        return it == NamedValues.end() ? nullptr : it->second;
    }
    bool isNonlocal(const std::string& name) const { return nonlocalVars.count(name) > 0; }

    // Register a nonlocal variable backed by a GC heap cell.
    // cellPtr is the i8* result of GC_malloc(8) — the cell address.
    // The current value (i8* boxed) must already be stored at *cellPtr by the caller.
    void defineNonlocalCell(const std::string& name, Value* cellPtr) {
        // Store the cell address in a dedicated i8* alloca slot
        Function* TheFunction = Builder.GetInsertBlock()->getParent();
        IRBuilder<> TmpB(&TheFunction->getEntryBlock(),
                         TheFunction->getEntryBlock().begin());
        Value* slot = TmpB.CreateAlloca(cellPtr->getType(), nullptr, name + "__cell_slot");
        Builder.CreateStore(cellPtr, slot);
        NamedValues[name] = slot;
        nonlocalVars.insert(name);
    }

    // Get the raw i8* cell pointer for a nonlocal variable (used at lambda-capture time).
    Value* getCellPtr(const std::string& name) {
        if (!nonlocalVars.count(name)) return nullptr;
        Value* slot = NamedValues[name];
        return Builder.CreateLoad(Type::getInt8PtrTy(Context), slot, name + "_cell");
    }

    std::map<std::string, Value*> snapshot() const { return NamedValues; }
    void restore(const std::map<std::string, Value*>& saved) { NamedValues = saved; }

    // Restore both values and nonlocal metadata (used when returning from lambda compilation)
    void restoreWithNonlocal(const std::map<std::string, Value*>& savedVals,
                              const std::set<std::string>& savedNonlocal) {
        NamedValues  = savedVals;
        nonlocalVars = savedNonlocal;
    }

    std::set<std::string> snapshotNonlocal() const { return nonlocalVars; }
};
