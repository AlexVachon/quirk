#pragma once
#include <iostream>
#include "ast.hpp"
#include "llvm/IR/IRBuilder.h"

using namespace llvm;

class StructGen;

class BuiltinGen {
    LLVMContext& Context;
    Module* TheModule;
    IRBuilder<>& Builder;
    StructGen* structGen;

   public:
    // Monomorphized struct → user-facing name (`Box__Int` → `Box[Int]`),
    // filled by Codegen from StructNode::genericDisplayName.
    std::map<std::string, std::string> displayNames;

    BuiltinGen(LLVMContext& ctx, Module* mod, IRBuilder<>& builder, StructGen* sg)
        : Context(ctx), TheModule(mod), Builder(builder), structGen(sg) {}

    void setStructGen(StructGen* sg) { structGen = sg; }

    void Initialize() {
        std::vector<Type*> printfArgs = {Type::getInt8PtrTy(Context)};
        FunctionType* printfType = FunctionType::get(Type::getInt32Ty(Context), printfArgs, true);
        Function::Create(printfType, Function::ExternalLinkage, "printf", TheModule);

        std::vector<Type*> sprintfArgs = {Type::getInt8PtrTy(Context), Type::getInt8PtrTy(Context)};
        FunctionType* sprintfType = FunctionType::get(Type::getInt32Ty(Context), sprintfArgs, true);
        Function::Create(sprintfType, Function::ExternalLinkage, "sprintf", TheModule);

        FunctionType* mallocType = FunctionType::get(
            Type::getInt8PtrTy(Context), {Type::getInt64Ty(Context)}, false);
        Function::Create(mallocType, Function::ExternalLinkage, "malloc", TheModule);

        FunctionType* freeType = FunctionType::get(
            Type::getVoidTy(Context), {Type::getInt8PtrTy(Context)}, false);
        Function::Create(freeType, Function::ExternalLinkage, "free", TheModule);

        FunctionType* exitType = FunctionType::get(
            Type::getVoidTy(Context), {Type::getInt32Ty(Context)}, false);
        Function::Create(exitType, Function::ExternalLinkage, "exit", TheModule);

        Type* voidPtrTy = Type::getInt8PtrTy(Context);
        Type* i32Ty = Type::getInt32Ty(Context);
        Type* voidTy = Type::getVoidTy(Context);

        Function::Create(FunctionType::get(voidPtrTy, false), Function::ExternalLinkage, "quirk_get_jmp_buf", TheModule);
        Function::Create(FunctionType::get(voidTy, false), Function::ExternalLinkage, "quirk_pop_try", TheModule);
        Function::Create(FunctionType::get(voidTy, {voidPtrTy}, false), Function::ExternalLinkage, "quirk_set_exception", TheModule);
        Function::Create(FunctionType::get(voidPtrTy, false), Function::ExternalLinkage, "quirk_get_exception", TheModule);
        Function::Create(FunctionType::get(i32Ty, false), Function::ExternalLinkage, "quirk_get_try_depth", TheModule);
        Function::Create(FunctionType::get(voidPtrTy, false), Function::ExternalLinkage, "quirk_get_current_jmp_buf", TheModule);
        Function::Create(FunctionType::get(voidTy, false), Function::ExternalLinkage, "quirk_unhandled_exception", TheModule);

#ifdef _WIN32
        // Windows x64: _setjmp(buf, frame). A NULL frame makes longjmp a
        // plain jump — with a frame it unwinds through SEH tables that JIT
        // code doesn't have (and Quirk has no destructors to run).
        Function* sj = Function::Create(FunctionType::get(i32Ty, {voidPtrTy, voidPtrTy}, false), Function::ExternalLinkage, "_setjmp", TheModule);
#else
        Function* sj = Function::Create(FunctionType::get(i32Ty, {voidPtrTy}, false), Function::ExternalLinkage, "_setjmp", TheModule);
#endif
        sj->addFnAttr(Attribute::ReturnsTwice);
        Function::Create(FunctionType::get(voidTy, {voidPtrTy, i32Ty}, false), Function::ExternalLinkage, "longjmp", TheModule);

        auto anyPtrTy = Type::getInt8PtrTy(Context);
        Type* intTy = Type::getInt64Ty(Context);   // Quirk Int
        Function::Create(FunctionType::get(anyPtrTy, {intTy},     false), Function::ExternalLinkage, "Core_Primitives_Any_box_int",    TheModule);
        Function::Create(FunctionType::get(anyPtrTy, {Type::getDoubleTy(Context)}, false), Function::ExternalLinkage, "Core_Primitives_Any_box_double", TheModule);
        Function::Create(FunctionType::get(anyPtrTy, {i32Ty},     false), Function::ExternalLinkage, "Core_Primitives_Any_box_bool",   TheModule);
        Function::Create(FunctionType::get(anyPtrTy, {i32Ty},     false), Function::ExternalLinkage, "Core_Primitives_Any_box_char",   TheModule);
        Function::Create(FunctionType::get(anyPtrTy, {anyPtrTy},  false), Function::ExternalLinkage, "Core_Primitives_Any_box_string", TheModule);
        Function::Create(FunctionType::get(anyPtrTy, {anyPtrTy},  false), Function::ExternalLinkage, "Core_Primitives_Any_box_list",   TheModule);
        Function::Create(FunctionType::get(anyPtrTy, {anyPtrTy},  false), Function::ExternalLinkage, "Core_Primitives_Any_box_map",    TheModule);
        // box_tuple — missing from this block before v3.24.0,
        // which made emitBox's Tuple branch silently fall back to
        // a null Constant when the helper couldn't be looked up
        // in the LLVM module. Tuples flowing through `Any` slots
        // (List.append items, etc.) lost their identity and
        // `print(xs)` rendered them as empty / "null" / garbage.
        Function::Create(FunctionType::get(anyPtrTy, {anyPtrTy},  false), Function::ExternalLinkage, "Core_Primitives_Any_box_tuple",  TheModule);
        Function::Create(FunctionType::get(anyPtrTy, {anyPtrTy},  false), Function::ExternalLinkage, "Core_Primitives_Any_box_callable", TheModule);
        Function::Create(FunctionType::get(anyPtrTy, {anyPtrTy},  false), Function::ExternalLinkage, "Core_Primitives_Any_box_ptr",    TheModule);
        Function::Create(FunctionType::get(anyPtrTy, {},           false), Function::ExternalLinkage, "Core_Primitives_Any_box_null",   TheModule);

        Function::Create(FunctionType::get(anyPtrTy, {anyPtrTy},  false), Function::ExternalLinkage, "Core_Primitives_Any_to_string", TheModule);
        Function::Create(FunctionType::get(anyPtrTy, {anyPtrTy},  false), Function::ExternalLinkage, "Core_Primitives_Any_to_str",    TheModule);
        Function::Create(FunctionType::get(anyPtrTy, {anyPtrTy},  false), Function::ExternalLinkage, "Core_Primitives_Any___str",     TheModule);
        Function::Create(FunctionType::get(anyPtrTy, {anyPtrTy},  false), Function::ExternalLinkage, "Core_Primitives_Any_get_type",  TheModule);
        Function::Create(FunctionType::get(intTy,    {anyPtrTy},  false), Function::ExternalLinkage, "Core_Primitives_Any_to_int",    TheModule);
        Function::Create(FunctionType::get(Type::getDoubleTy(Context), {anyPtrTy}, false), Function::ExternalLinkage, "Core_Primitives_Any_to_float", TheModule);
        Function::Create(FunctionType::get(i32Ty,    {anyPtrTy, anyPtrTy}, false), Function::ExternalLinkage, "Core_Primitives_Any_isinstance", TheModule);

        // Core_Primitives_Bool_str is intentionally NOT pre-declared here.
        // Pass 3 declares it with the correct %String* return type from bool.quirk's extern.
        // Pre-declaring with i8* causes a type conflict that makes all Bool→String calls return i8*.
        auto strPtrTy = Type::getInt8PtrTy(Context);
        Function::Create(FunctionType::get(i32Ty, {strPtrTy, strPtrTy}, false), Function::ExternalLinkage, "Core_Primitives_Quirk_isinstance", TheModule);

        // libc file I/O — backing the read_file/write_file builtins.
        // Signatures match the selfhost compiler's `ensure_decl`
        // calls so both compilers emit interchangeable IR.
        Type* i64Ty = Type::getInt64Ty(Context);
        Function::Create(FunctionType::get(voidPtrTy, {voidPtrTy, voidPtrTy}, false),
                         Function::ExternalLinkage, "fopen", TheModule);
        Function::Create(FunctionType::get(i32Ty, {voidPtrTy}, false),
                         Function::ExternalLinkage, "fclose", TheModule);
        Function::Create(FunctionType::get(i32Ty, {voidPtrTy, i64Ty, i32Ty}, false),
                         Function::ExternalLinkage, "fseek", TheModule);
        Function::Create(FunctionType::get(i64Ty, {voidPtrTy}, false),
                         Function::ExternalLinkage, "ftell", TheModule);
        Function::Create(FunctionType::get(i64Ty, {voidPtrTy, i64Ty, i64Ty, voidPtrTy}, false),
                         Function::ExternalLinkage, "fread", TheModule);
        Function::Create(FunctionType::get(i64Ty, {voidPtrTy, i64Ty, i64Ty, voidPtrTy}, false),
                         Function::ExternalLinkage, "fwrite", TheModule);

        // NOTE: Sys_arg_count / Sys_arg_get are intentionally NOT
        // pre-declared here. sys.quirk auto-imports `extern define
        // arg_count() -> Int` and `arg_get(i: Int) -> String`,
        // which produce LLVM declarations with the correct
        // `String*` return type. Pre-declaring with `i8*` would
        // win (first declaration set the type), making the call
        // result flow through codegen as an i8* — write_file's
        // stringBuffer would then bypass the struct-field GEP
        // and pass the raw String*-cast-to-i8* to fopen, which
        // interprets the first 8 bytes (a pointer) as the
        // pathname. That's exactly the "garbage filename"
        // symptom alpha.42 thought it had fixed.
    }

    bool isBuiltin(const std::string& name) {
        return name == "print" || name == "printf" || name == "malloc" || name == "free"
            || name == "type" || name == "str" || name == "write" || name == "writeln"
            || name == "read_file" || name == "write_file"
            || name == "arg_count" || name == "arg_get"
            || name == "eprint"
            || name == "_str_join";
    }

    Value* handleBuiltin(const std::string& name, CallNode* call,
                         std::function<Value*(Node*)> exprHandler) {
        if (name == "print")      return generatePrint(call, exprHandler);
        if (name == "printf")     return generatePrintf(call, exprHandler);
        if (name == "type")       return generateType(call, exprHandler);
        if (name == "str")        return generateStr(call, exprHandler);
        if (name == "write")      return generateWrite(call, exprHandler, false);
        if (name == "writeln")    return generateWrite(call, exprHandler, true);
        if (name == "read_file")  return generateReadFile(call, exprHandler);
        if (name == "write_file") return generateWriteFile(call, exprHandler);
        if (name == "arg_count")  return generateArgCount(call, exprHandler);
        if (name == "arg_get")    return generateArgGet(call, exprHandler);
        if (name == "eprint")     return generateEPrint(call, exprHandler);
        if (name == "_str_join")  return generateStrJoin(call, exprHandler);
        return nullptr;
    }

    // _str_join(parts: List<String>) -> String — single-pass
    // sum of lengths + one buffer, copied by length (zero bytes kept).
    // Both compilers expose this; C++ side forwards to the
    // runtime helper `Core_String__str_join` (which uses
    // the List/String C ABI directly).
    Value* generateStrJoin(CallNode* call, std::function<Value*(Node*)> exprHandler) {
        if (call->args.size() != 1) return nullptr;
        Value* listVal = exprHandler(call->args[0].value.get());
        if (!listVal) return nullptr;
        Type* i8PtrTy = Type::getInt8PtrTy(Context);
        Type* strPtrTy = structGen->getStringPtrType();
        Function* fn = TheModule->getFunction("Core_String__str_join");
        if (!fn) {
            // Declare with opaque (i8*) param/return so we don't
            // need to know the concrete List* / String* struct
            // types in this header. The C symbol's ABI matches.
            FunctionType* ft = FunctionType::get(i8PtrTy, {i8PtrTy}, false);
            fn = Function::Create(ft, Function::ExternalLinkage,
                                  "Core_String__str_join", TheModule);
        }
        Value* listAsI8 = Builder.CreateBitCast(listVal, i8PtrTy);
        Value* res = Builder.CreateCall(fn, {listAsI8});
        if (res->getType() != strPtrTy)
            res = Builder.CreateBitCast(res, strPtrTy);
        return res;
    }

    // eprint(s: String) -> Int. Mirrors the selfhost lowering:
    // libc `write(2, buf, strlen(buf))` then a single-byte
    // newline `write(2, "\n", 1)`. Returns i32 0; the value
    // isn't observed at the call site since eprint is used
    // statement-side.
    Value* generateEPrint(CallNode* call, std::function<Value*(Node*)> exprHandler) {
        if (call->args.size() != 1) return nullptr;
        Value* strVal = exprHandler(call->args[0].value.get());
        Value* buf    = stringBuffer(strVal);
        if (!buf) return nullptr;

        Type* i32Ty = Type::getInt32Ty(Context);
        Type* i64Ty = Type::getInt64Ty(Context);
        Type* i8PtrTy = Type::getInt8PtrTy(Context);

        Function* writeFn = TheModule->getFunction("write");
        if (!writeFn) {
            FunctionType* ft = FunctionType::get(i64Ty,
                {i32Ty, i8PtrTy, i64Ty}, false);
            writeFn = Function::Create(ft, Function::ExternalLinkage,
                                       "write", TheModule);
        }
        Function* strlenFn = TheModule->getFunction("strlen");
        if (!strlenFn) {
            FunctionType* ft = FunctionType::get(i64Ty, {i8PtrTy}, false);
            strlenFn = Function::Create(ft, Function::ExternalLinkage,
                                        "strlen", TheModule);
        }
        Value* fdStderr = ConstantInt::get(i32Ty, 2);
        Value* len = Builder.CreateCall(strlenFn, {buf});
        Builder.CreateCall(writeFn, {fdStderr, buf, len});
        Value* nl = Builder.CreateGlobalStringPtr("\n");
        Builder.CreateCall(writeFn, {fdStderr, nl, ConstantInt::get(i64Ty, 1)});
        return ConstantInt::get(i32Ty, 0);
    }

    // arg_count() -> Int — forwards to Sys_arg_count (sys.c)
    Value* generateArgCount(CallNode* call, std::function<Value*(Node*)>) {
        if (!call->args.empty()) return nullptr;
        Function* fn = TheModule->getFunction("Sys_arg_count");
        if (!fn) return nullptr;
        return Builder.CreateCall(fn, {});
    }

    // arg_get(i: Int) -> String — forwards to Sys_arg_get,
    // which already returns String* (allocated in the
    // runtime). The C-side signature declares the return as
    // i8* for ABI simplicity — we bitcast back to the
    // module's String pointer type so user code can call
    // .length() / .substring() etc. directly. Wrapping in a
    // fresh String would produce a String-of-String, with
    // _buffer pointing at a struct instead of a c-string —
    // any subsequent libc-backed builtin (read_file, etc.)
    // would silently read garbage from the path.
    Value* generateArgGet(CallNode* call, std::function<Value*(Node*)> exprHandler) {
        if (call->args.size() != 1) return nullptr;
        Value* idx = exprHandler(call->args[0].value.get());
        if (!idx) return nullptr;
        Function* fn = TheModule->getFunction("Sys_arg_get");
        if (!fn) return nullptr;
        Type* idxTy = fn->getFunctionType()->getParamType(0);
        if (idx->getType() != idxTy) {
            if (idx->getType()->isIntegerTy())
                idx = Builder.CreateIntCast(idx, idxTy, true);
            else
                return nullptr;
        }
        Value* raw = Builder.CreateCall(fn, {idx});
        Type* strPtrTy = structGen->getStringPtrType();
        if (raw->getType() != strPtrTy)
            raw = Builder.CreateBitCast(raw, strPtrTy);
        return raw;
    }

    // Extract the underlying i8* buffer from a Quirk-String value.
    // The compiler routes String literals/locals as `%String*`
    // (a struct with `_buffer: i8*`). For raw i8* values that
    // somehow slipped through, return as-is.
    Value* stringBuffer(Value* v) {
        if (!v) return nullptr;
        Type* ty = v->getType();
        if (ty->isPointerTy()) {
            Type* elem = ty->getPointerElementType();
            if (elem->isStructTy()) {
                Value* bufPtr = structGen->getMemberPtr(v, "_buffer");
                if (bufPtr)
                    return Builder.CreateLoad(Type::getInt8PtrTy(Context), bufPtr);
            }
            if (elem->isIntegerTy(8)) return v;
        }
        return v;
    }

    // read_file(path: String) -> String
    // Lowers to fopen + fseek/ftell/fseek + malloc + fread +
    // null-terminate + fclose, then wraps the resulting i8*
    // into a freshly allocated String. Now NULL-safe: if fopen
    // returns null (missing file, permission denied, etc.) we
    // return an empty String instead of segfaulting in fseek.
    Value* generateReadFile(CallNode* call, std::function<Value*(Node*)> exprHandler) {
        if (call->args.size() != 1) return nullptr;
        Value* pathVal = exprHandler(call->args[0].value.get());
        Value* pathBuf = stringBuffer(pathVal);
        if (!pathBuf) return nullptr;

        Type* i8PtrTy = Type::getInt8PtrTy(Context);
        Type* i64Ty   = Type::getInt64Ty(Context);
        Type* i32Ty   = Type::getInt32Ty(Context);

        Function* fopenFn  = TheModule->getFunction("fopen");
        Function* fcloseFn = TheModule->getFunction("fclose");
        Function* fseekFn  = TheModule->getFunction("fseek");
        Function* ftellFn  = TheModule->getFunction("ftell");
        Function* freadFn  = TheModule->getFunction("fread");
        Function* mallocFn = TheModule->getFunction("malloc");
        if (!fopenFn || !fcloseFn || !fseekFn || !ftellFn || !freadFn || !mallocFn)
            return nullptr;

        Function* parent = Builder.GetInsertBlock()->getParent();
        BasicBlock* okBB   = BasicBlock::Create(Context, "rd.ok",   parent);
        BasicBlock* failBB = BasicBlock::Create(Context, "rd.fail", parent);
        BasicBlock* endBB  = BasicBlock::Create(Context, "rd.end",  parent);

        // Stack slot for the resulting buffer pointer; written
        // in both branches and loaded at the merge point.
        IRBuilder<> entryB(&parent->getEntryBlock(),
                           parent->getEntryBlock().getFirstInsertionPt());
        Value* resSlot = entryB.CreateAlloca(i8PtrTy, nullptr, "rd.res");

        Value* mode = Builder.CreateGlobalStringPtr("r");
        Value* fp   = Builder.CreateCall(fopenFn, {pathBuf, mode});
        Value* isNull = Builder.CreateICmpEQ(
            fp, ConstantPointerNull::get(cast<PointerType>(i8PtrTy)));
        Builder.CreateCondBr(isNull, failBB, okBB);

        // Fail path: allocate a 1-byte buffer holding just '\0'
        // so callers see a String with empty contents.
        Builder.SetInsertPoint(failBB);
        Value* emptyBuf = Builder.CreateCall(mallocFn, {ConstantInt::get(i64Ty, 1)});
        Builder.CreateStore(ConstantInt::get(Type::getInt8Ty(Context), 0), emptyBuf);
        Builder.CreateStore(emptyBuf, resSlot);
        Builder.CreateBr(endBB);

        // Ok path: full fseek/ftell/fread/null-terminate/fclose.
        Builder.SetInsertPoint(okBB);
        Builder.CreateCall(fseekFn, {fp, ConstantInt::get(i64Ty, 0), ConstantInt::get(i32Ty, 2)});
        Value* size = Builder.CreateCall(ftellFn, {fp});
        Builder.CreateCall(fseekFn, {fp, ConstantInt::get(i64Ty, 0), ConstantInt::get(i32Ty, 0)});
        Value* allocSize = Builder.CreateAdd(size, ConstantInt::get(i64Ty, 1));
        Value* buf = Builder.CreateCall(mallocFn, {allocSize});
        Builder.CreateCall(freadFn,
            {buf, ConstantInt::get(i64Ty, 1), size, fp});
        Value* nulSlot = Builder.CreateGEP(Type::getInt8Ty(Context), buf, size);
        Builder.CreateStore(ConstantInt::get(Type::getInt8Ty(Context), 0), nulSlot);
        Builder.CreateCall(fcloseFn, {fp});
        Builder.CreateStore(buf, resSlot);
        Builder.CreateBr(endBB);

        Builder.SetInsertPoint(endBB);
        Value* finalBuf = Builder.CreateLoad(i8PtrTy, resSlot);
        return structGen->allocateAndInit("String", {finalBuf});
    }

    // write_file(path: String, content: String) -> Int
    // Lowers to fopen("w") + strlen(content) + fwrite + fclose.
    // Returns 0 (the value the selfhost lowering also returns).
    Value* generateWriteFile(CallNode* call, std::function<Value*(Node*)> exprHandler) {
        if (call->args.size() != 2) return nullptr;
        Value* pathVal    = exprHandler(call->args[0].value.get());
        Value* contentVal = exprHandler(call->args[1].value.get());
        Value* pathBuf    = stringBuffer(pathVal);
        Value* contentBuf = stringBuffer(contentVal);
        if (!pathBuf || !contentBuf) return nullptr;

        Type* i64Ty = Type::getInt64Ty(Context);

        Function* fopenFn  = TheModule->getFunction("fopen");
        Function* fcloseFn = TheModule->getFunction("fclose");
        Function* fwriteFn = TheModule->getFunction("fwrite");
        Function* strlenFn = TheModule->getFunction("strlen");
        if (!strlenFn) {
            FunctionType* ft = FunctionType::get(i64Ty,
                {Type::getInt8PtrTy(Context)}, false);
            strlenFn = Function::Create(ft, Function::ExternalLinkage,
                                        "strlen", TheModule);
        }
        if (!fopenFn || !fcloseFn || !fwriteFn) return nullptr;

        Value* mode = Builder.CreateGlobalStringPtr("w");
        Value* fp   = Builder.CreateCall(fopenFn, {pathBuf, mode});
        Value* len  = Builder.CreateCall(strlenFn, {contentBuf});
        Builder.CreateCall(fwriteFn,
            {contentBuf, ConstantInt::get(i64Ty, 1), len, fp});
        Builder.CreateCall(fcloseFn, {fp});
        return ConstantInt::get(Type::getInt32Ty(Context), 0);
    }

    // Convert an already-evaluated LLVM Value* to a String*.
    // Shared by str(), write(), and the struct branch of generatePrint.
    Value* valueToString(Value* val) {
        if (!val) return nullptr;
        Type* ty = val->getType();

        if (ty->isPointerTy()) {
            Type* elem = ty->getPointerElementType();
            if (elem->isStructTy()) {
                StructType* st = cast<StructType>(elem);
                std::string sName = st->getName().str();
                if (sName.find("struct.") == 0) sName = sName.substr(7);
                size_t dotPos = sName.find('.');
                if (dotPos != std::string::npos && std::isdigit(sName[dotPos + 1]))
                    sName = sName.substr(0, dotPos);

                if (sName == "String") {
                    FunctionCallee fn = TheModule->getOrInsertFunction(
                        "quirk_string_display", FunctionType::get(ty, {ty}, false));
                    return Builder.CreateCall(fn, {val});
                }
                if (sName == "Any") {
                    Function* fn = TheModule->getFunction("Core_Primitives_Any_to_string");
                    if (fn) return Builder.CreateCall(fn, {val});
                }
                // User-defined struct — call its __str
                Value* result = structGen->generateStrCall(val, sName);
                if (result) return result;
                // No __str: return "<TypeName>"
                Value* raw = Builder.CreateGlobalStringPtr("<" + sName + ">");
                return structGen->allocateAndInit("String", {raw});
            }
            // i8* opaque — tagged int or boxed Any; quirk_opaque_to_string always
            // returns String* in memory even though its C declaration says void*.
            // Bitcast the i8* result to String* so the caller can access _buffer.
            if (elem->isIntegerTy(8)) {
                Function* fn = TheModule->getFunction("quirk_opaque_to_string");
                if (!fn) {
                    FunctionType* ft = FunctionType::get(
                        Type::getInt8PtrTy(Context),
                        {Type::getInt8PtrTy(Context)}, false);
                    fn = Function::Create(ft, Function::ExternalLinkage,
                                          "quirk_opaque_to_string", TheModule);
                }
                Value* raw = Builder.CreateCall(fn, {val});
                Type* strPtrTy = structGen->getStringPtrType();
                if (strPtrTy != Type::getInt8PtrTy(Context))
                    return Builder.CreateBitCast(raw, strPtrTy);
                return raw;
            }
        }

        if (ty->isIntegerTy(1)) {
            Value* raw = Builder.CreateSelect(val,
                Builder.CreateGlobalStringPtr("true"),
                Builder.CreateGlobalStringPtr("false"));
            return structGen->allocateAndInit("String", {raw});
        }
        if (ty->isIntegerTy(8)) {
            Function* fn = TheModule->getFunction("Core_Primitives_Char_str");
            if (fn) {
                Value* r = Builder.CreateCall(fn, {val});
                if (r->getType()->isPointerTy() &&
                    r->getType()->getPointerElementType()->isIntegerTy(8))
                    return structGen->allocateAndInit("String", {r});
                return r;
            }
        }
        if (ty->isIntegerTy()) {
            Function* fn = TheModule->getFunction("Core_Primitives_Int_str");
            if (fn) {
                Value* r = Builder.CreateCall(fn, {val});
                if (r->getType()->isPointerTy() &&
                    r->getType()->getPointerElementType()->isIntegerTy(8))
                    return structGen->allocateAndInit("String", {r});
                return r;
            }
            // Fallback: sprintf into a temp buffer
            Value* raw = Builder.CreateGlobalStringPtr("<int>");
            return structGen->allocateAndInit("String", {raw});
        }
        if (ty->isDoubleTy()) {
            Function* fn = TheModule->getFunction("Core_Primitives_Double_str");
            if (fn) {
                Value* r = Builder.CreateCall(fn, {val});
                if (r->getType()->isPointerTy() &&
                    r->getType()->getPointerElementType()->isIntegerTy(8))
                    return structGen->allocateAndInit("String", {r});
                return r;
            }
        }
        Value* raw = Builder.CreateGlobalStringPtr("<unknown>");
        return structGen->allocateAndInit("String", {raw});
    }

    // str(x) -> String  — first-class Any-to-string conversion
    Value* generateStr(CallNode* call, std::function<Value*(Node*)> exprHandler) {
        if (call->args.empty()) {
            Value* empty = Builder.CreateGlobalStringPtr("");
            return structGen->allocateAndInit("String", {empty});
        }
        Value* val = exprHandler(call->args[0].value.get());
        return valueToString(val);
    }

    // write(x) / writeln(x) — print without/with trailing newline
    Value* generateWrite(CallNode* call, std::function<Value*(Node*)> exprHandler, bool newline) {
        Function* printfFunc = TheModule->getFunction("printf");
        if (!printfFunc) return nullptr;

        for (auto& arg : call->args) {
            Value* val = exprHandler(arg.value.get());
            if (!val) continue;

            Type* ty = val->getType();
            Value* fmtStr = Builder.CreateGlobalStringPtr(newline ? "%s\n" : "%s");
            Value* fmtInt = Builder.CreateGlobalStringPtr(newline ? "%lld\n" : "%lld");

            if (ty->isIntegerTy(1)) {
                Value* s = Builder.CreateSelect(val,
                    Builder.CreateGlobalStringPtr(newline ? "true\n" : "true"),
                    Builder.CreateGlobalStringPtr(newline ? "false\n" : "false"));
                Builder.CreateCall(printfFunc, {Builder.CreateGlobalStringPtr("%s"), s});
            } else if (ty->isIntegerTy(8)) {
                Builder.CreateCall(printfFunc, {Builder.CreateGlobalStringPtr(newline ? "%c\n" : "%c"), val});
            } else if (ty->isIntegerTy()) {
                Builder.CreateCall(printfFunc, {fmtInt, Builder.CreateSExtOrTrunc(val, Type::getInt64Ty(Context))});
            } else if (ty->isDoubleTy()) {
                // quirk_print_double: same text as Double.str() (1.5, not 1.500000).
                Builder.CreateCall(TheModule->getOrInsertFunction("quirk_print_double",
                    Type::getVoidTy(Context), Type::getDoubleTy(Context), Type::getInt32Ty(Context)),
                    {val, Builder.getInt32(newline ? 1 : 0)});
            } else {
                // Anything else: convert to String then print the buffer
                Value* strObj = valueToString(val);
                if (strObj && strObj->getType()->isPointerTy() &&
                    strObj->getType()->getPointerElementType()->isStructTy()) {
                    Value* bufPtr = structGen->getMemberPtr(strObj, "_buffer");
                    if (bufPtr) {
                        Value* cStr = Builder.CreateLoad(Type::getInt8PtrTy(Context), bufPtr);
                        Builder.CreateCall(printfFunc, {fmtStr, cStr});
                    }
                } else if (strObj && strObj->getType()->isPointerTy() &&
                           strObj->getType()->getPointerElementType()->isIntegerTy(8)) {
                    Builder.CreateCall(printfFunc, {fmtStr, strObj});
                }
            }
        }
        return nullptr;
    }

    Value* generateType(CallNode* call, std::function<Value*(Node*)> exprHandler) {
        if (call->args.empty()) return nullptr;
        Value* val = exprHandler(call->args[0].value.get());
        if (!val) return nullptr;

        Type* llvmType = val->getType();

        auto makeTypeString = [&](const std::string& name) -> Value* {
            Value* raw = Builder.CreateGlobalStringPtr(name);
            std::vector<Value*> args = {raw};
            return structGen->allocateAndInit("String", args);
        };

        // Pointer types: struct*, Any*, i8*
        if (llvmType->isPointerTy()) {
            Type* elem = llvmType->getPointerElementType();
            if (elem->isStructTy()) {
                StructType* st = cast<StructType>(elem);
                std::string structName = st->getName().str();
                if (structName.find("struct.") == 0) structName = structName.substr(7);
                size_t dotPos = structName.find('.');
                if (dotPos != std::string::npos && std::isdigit(structName[dotPos + 1]))
                    structName = structName.substr(0, dotPos);

                if (structName == "Any") {
                    // Runtime dispatch via the Any tag
                    Function* getType = TheModule->getFunction("Core_Primitives_Any_get_type");
                    if (getType) return Builder.CreateCall(getType, {val});
                }
                auto dn = displayNames.find(structName);
                std::string shown = dn != displayNames.end() ? dn->second : structName;
                // The name as written (`Button` for ui.Button), as the
                // runtime type registration gives for untyped values.
                if (quirk::typeDisplayNames().count(structName) ||
                    quirk::typeDisplayNames().count(structName.substr(0, structName.find("__"))))
                    shown = quirk::withoutModule(shown);
                return makeTypeString(shown);
            }
            // i8* opaque — may be a tagged integer or boxed Any*; use the safe helper
            // that checks the pointer value before dereferencing (avoids segfault on tagged ints).
            Function* opaqueGetType = TheModule->getFunction("quirk_opaque_get_type");
            if (!opaqueGetType) {
                Type* retTy = TheModule->getFunction("Core_Primitives_Any_get_type")
                    ? TheModule->getFunction("Core_Primitives_Any_get_type")->getReturnType()
                    : (Type*)Type::getInt8PtrTy(Context);
                FunctionType* ft = FunctionType::get(retTy, {Type::getInt8PtrTy(Context)}, false);
                opaqueGetType = Function::Create(ft, Function::ExternalLinkage, "quirk_opaque_get_type", TheModule);
            }
            return Builder.CreateCall(opaqueGetType, {val});
        }

        // Primitive LLVM types — known statically
        if (llvmType->isIntegerTy(1))  return makeTypeString("Bool");
        if (llvmType->isIntegerTy())   return makeTypeString("Int");
        if (llvmType->isDoubleTy())    return makeTypeString("Double");
        return makeTypeString("Unknown");
    }

    Value* generatePrintf(CallNode* call, std::function<Value*(Node*)> exprHandler) {
        Function* func = TheModule->getFunction("printf");
        if (!func) return nullptr;
        std::vector<Value*> args;
        for (auto& a : call->args) args.push_back(exprHandler(a.value.get()));
        return Builder.CreateCall(func, args);
    }

    Value* generateIntToString(Value* val) {
        if (val->getType()->isIntegerTy(1)) {
            Function* f = TheModule->getFunction("Core_Primitives_Bool_str");
            if (f) return Builder.CreateCall(f, {val});
        }
        if (val->getType()->getIntegerBitWidth() != 64)
            val = Builder.CreateIntCast(val, Type::getInt64Ty(Context), true);

        Function* f = TheModule->getFunction("Core_Primitives_Int_str");
        if (f) return Builder.CreateCall(f, {val});

        Function* mallocFunc = TheModule->getFunction("malloc");
        Value* buffer = Builder.CreateCall(mallocFunc, {ConstantInt::get(Type::getInt64Ty(Context), 32)});
        Function* sprintfFunc = TheModule->getFunction("sprintf");
        Value* fmt = Builder.CreateGlobalStringPtr("%lld");
        Builder.CreateCall(sprintfFunc, {buffer, fmt, val});
        std::vector<Value*> ctorArgs = {buffer};
        return structGen->allocateAndInit("String", ctorArgs);
    }

    Value* generateDoubleToString(Value* val) {
        Function* f = TheModule->getFunction("Core_Primitives_Double_str");
        if (f) return Builder.CreateCall(f, {val});

        Function* f2s = TheModule->getFunction("Core_String_float_to_str");
        if (f2s) {
            Value* rawStr = Builder.CreateCall(f2s, {val});
            std::vector<Value*> ctorArgs = {rawStr};
            return structGen->allocateAndInit("String", ctorArgs);
        }
        return nullptr;
    }

    Value* generateStringConcat(Value* L, Value* R) {
        Function* addFunc = TheModule->getFunction("Core_String_String___add");
        if (addFunc) return Builder.CreateCall(addFunc, {L, R});
        return L;
    }

    Value* generateStringCompare(Value* L, Value* R, std::string op) {
        Function* eqFunc = TheModule->getFunction("Core_String_String___eq");
        if (!eqFunc) return ConstantInt::getFalse(Context);
        Value* res = Builder.CreateCall(eqFunc, {L, R});
        if (op == "!=") return Builder.CreateNot(res);
        return res;
    }

    // `print(a, b, ...)`: the values separated by `sep` (default " ") and
    // followed by `end` (default "\n"), as in Python. (Until v7.23.0 each
    // value went on its own line.)
    Value* generatePrint(CallNode* call, std::function<Value*(Node*)> exprHandler) {
        Function* printfFunc = TheModule->getFunction("printf");

        Node* sepNode = nullptr;
        Node* endNode = nullptr;
        std::vector<Node*> values;
        for (auto& arg : call->args) {
            if (arg.name == "sep") sepNode = arg.value.get();
            else if (arg.name == "end") endNode = arg.value.get();
            else values.push_back(arg.value.get());
        }
        // A String argument as a C string (for fputs).
        auto cText = [&](Node* n, const char* dflt) -> Value* {
            if (!n) return Builder.CreateGlobalStringPtr(dflt);
            Value* v = exprHandler(n);
            if (v && v->getType()->isPointerTy() && v->getType()->getPointerElementType()->isStructTy()) {
                Value* bufPtr = structGen->getMemberPtr(valueToString(v), "_buffer");
                if (bufPtr) return Builder.CreateLoad(Type::getInt8PtrTy(Context), bufPtr);
            }
            if (v && v->getType()->isPointerTy() && v->getType()->getPointerElementType()->isIntegerTy(8)) {
                StructType* strTy = StructType::getTypeByName(Context, "String");
                if (!strTy) strTy = StructType::getTypeByName(Context, "struct.String");
                if (!strTy) return Builder.CreateGlobalStringPtr(dflt);
                FunctionCallee toStr = TheModule->getOrInsertFunction("quirk_opaque_to_string",
                    PointerType::getUnqual(strTy), Type::getInt8PtrTy(Context));
                Value* bufPtr = structGen->getMemberPtr(Builder.CreateCall(toStr, {v}), "_buffer");
                if (bufPtr) return Builder.CreateLoad(Type::getInt8PtrTy(Context), bufPtr);
            }
            return Builder.CreateGlobalStringPtr(dflt);
        };
        FunctionCallee fputsFn = TheModule->getOrInsertFunction("quirk_print_text",
            Type::getVoidTy(Context), Type::getInt8PtrTy(Context));
        Value* sepText = sepNode ? cText(sepNode, " ") : nullptr;

        for (size_t vi = 0; vi < values.size(); vi++) {
            if (vi > 0) Builder.CreateCall(fputsFn, {sepText ? sepText : Builder.CreateGlobalStringPtr(" ")});
            Value* val = exprHandler(values[vi]);
            if (!val) continue;

            Type* type = val->getType();

            if (type->isPointerTy() && type->getPointerElementType()->isStructTy()) {
                StructType* st = cast<StructType>(type->getPointerElementType());
                std::string structName = st->getName().str();
                if (structName.find("struct.") == 0) structName = structName.substr(7);
                size_t dotPos = structName.find('.');
                if (dotPos != std::string::npos && std::isdigit(structName[dotPos+1]))
                    structName = structName.substr(0, dotPos);

                if (structName == "String") {
                    // valueToString null-guards (null String prints "null").
                    Value* bufPtr = structGen->getMemberPtr(valueToString(val), "_buffer");
                    if (bufPtr) {
                        Value* cStr = Builder.CreateLoad(Type::getInt8PtrTy(Context), bufPtr);
                        Value* fmt = Builder.CreateGlobalStringPtr("%s");
                        Builder.CreateCall(printfFunc, {fmt, cStr});
                    }
                } else if (structName == "Any") {
                    Function* anyStr = TheModule->getFunction("Core_Primitives_Any_to_string");
                    if (anyStr) {
                        Value* strObj = Builder.CreateCall(anyStr, {val});
                        Value* bufPtr = structGen->getMemberPtr(strObj, "_buffer");
                        if (bufPtr) {
                            Value* cStr = Builder.CreateLoad(Type::getInt8PtrTy(Context), bufPtr);
                            Value* fmt = Builder.CreateGlobalStringPtr("%s");
                            Builder.CreateCall(printfFunc, {fmt, cStr});
                        }
                    }
                } else {
                    // A null struct value prints "null" (its __str would
                    // dereference it).
                    Function* curFn = Builder.GetInsertBlock()->getParent();
                    BasicBlock* nullBB = BasicBlock::Create(Context, "print_null", curFn);
                    BasicBlock* objBB  = BasicBlock::Create(Context, "print_obj", curFn);
                    BasicBlock* doneBB = BasicBlock::Create(Context, "print_done", curFn);
                    Builder.CreateCondBr(Builder.CreateIsNull(val), nullBB, objBB);
                    Builder.SetInsertPoint(nullBB);
                    Builder.CreateCall(printfFunc, {Builder.CreateGlobalStringPtr("%s"),
                                                    Builder.CreateGlobalStringPtr("null")});
                    Builder.CreateBr(doneBB);
                    Builder.SetInsertPoint(objBB);
                    Value* strObj = structGen->generateStrCall(val, structName);
                    if (strObj) {
                        if (strObj->getType()->isPointerTy() &&
                            strObj->getType()->getPointerElementType()->isStructTy()) {
                            Value* bufPtr = structGen->getMemberPtr(strObj, "_buffer");
                            if (bufPtr) {
                                Value* cStr = Builder.CreateLoad(Type::getInt8PtrTy(Context), bufPtr);
                                Value* fmt = Builder.CreateGlobalStringPtr("%s");
                                Builder.CreateCall(printfFunc, {fmt, cStr});
                            }
                        } else if (strObj->getType()->isPointerTy() &&
                                   strObj->getType()->getPointerElementType()->isIntegerTy(8)) {
                            Value* fmt = Builder.CreateGlobalStringPtr("%s");
                            Builder.CreateCall(printfFunc, {fmt, strObj});
                        }
                    } else if (structGen->inheritsFrom(structName, "String")) {
                        // String subclass with no __str override — read the String buffer directly.
                        // The layout is identical to String (no __type_id since String is
                        // extern-backed), so bitcasting to String* is safe.
                        StructType* strTy = StructType::getTypeByName(Context, "String");
                        if (!strTy) strTy = StructType::getTypeByName(Context, "struct.String");
                        if (strTy) {
                            Value* asStr = Builder.CreateBitCast(val, PointerType::getUnqual(strTy));
                            Value* bufPtr = structGen->getMemberPtr(asStr, "buffer");
                            if (bufPtr) {
                                Value* cStr = Builder.CreateLoad(Type::getInt8PtrTy(Context), bufPtr);
                                Value* fmt = Builder.CreateGlobalStringPtr("%s");
                                Builder.CreateCall(printfFunc, {fmt, cStr});
                            }
                        }
                    } else {
                        Value* fmt = Builder.CreateGlobalStringPtr("<%s at %p>");
                        Value* nameVal = Builder.CreateGlobalStringPtr(
                            displayNames.count(structName) ? displayNames[structName] : structName);
                        Builder.CreateCall(printfFunc, {fmt, nameVal, val});
                    }
                    if (!Builder.GetInsertBlock()->getTerminator()) Builder.CreateBr(doneBB);
                    Builder.SetInsertPoint(doneBB);
                }
            } else if (type->isIntegerTy()) {
                if (type->getIntegerBitWidth() == 1) {
                    Value* trueStr  = Builder.CreateGlobalStringPtr("true");
                    Value* falseStr = Builder.CreateGlobalStringPtr("false");
                    Value* str = Builder.CreateSelect(val, trueStr, falseStr, "bool_str");
                    Value* fmt = Builder.CreateGlobalStringPtr("%s");
                    Builder.CreateCall(printfFunc, {fmt, str});
                } else if (type->getIntegerBitWidth() == 8) {
                    Value* fmt = Builder.CreateGlobalStringPtr("%c");
                    Builder.CreateCall(printfFunc, {fmt, val});
                } else {
                    Value* fmt = Builder.CreateGlobalStringPtr("%lld");
                    Builder.CreateCall(printfFunc, {fmt, Builder.CreateSExtOrTrunc(val, Type::getInt64Ty(Context))});
                }
            } else if (type->isDoubleTy()) {
                Builder.CreateCall(TheModule->getOrInsertFunction("quirk_print_double",
                    Type::getVoidTy(Context), Type::getDoubleTy(Context), Type::getInt32Ty(Context)),
                    {val, Builder.getInt32(0)});
            } else if (type->isPointerTy() && type->getPointerElementType()->isIntegerTy(8)) {
                // i8* may be a boxed String* (from map.get / Any-typed returns).
                // quirk_print_opaque distinguishes heap String* from tagged-int pointers.
                Function* printOpaque = TheModule->getFunction("quirk_print_opaque_bare");
                if (!printOpaque) {
                    FunctionType* ft = FunctionType::get(
                        Type::getVoidTy(Context), {Type::getInt8PtrTy(Context)}, false);
                    printOpaque = Function::Create(ft, Function::ExternalLinkage,
                        "quirk_print_opaque_bare", TheModule);
                }
                Builder.CreateCall(printOpaque, {val});
            }
        }

        Builder.CreateCall(fputsFn, {cText(endNode, "\n")});
        return ConstantInt::get(Type::getInt32Ty(Context), 0);
    }
};
