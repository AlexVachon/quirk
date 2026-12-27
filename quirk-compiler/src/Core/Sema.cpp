#include <iostream>
#include <algorithm>
#include <functional>
#include <sstream>
#include <cerrno>
#include <cstdlib>
#include "sema.hpp"
#include "ErrorCodes.hpp"
#include "typenames.hpp"
#include "parser.hpp"   // GenericTemplate (monomorphization)

std::string Sema::currentClass = "";

// Strip generic type args: "List[T]" -> "List", "Map[K, V]" -> "Map", "Int" -> "Int"
static std::string baseType(const std::string& t) {
    auto pos = t.find('[');
    return pos != std::string::npos ? t.substr(0, pos) : t;
}

// `Int32` (a C `int`, for extern signatures) type-checks as `Int`; only
// codegen keeps it 32-bit, converting at the call boundary.
static std::string canonIntType(const std::string& t) {
    return t == "Int32" ? "Int" : t;
}

// Extract the comma-separated type args from a parameterized type:
//   "Box[Int]"          -> ["Int"]
//   "Map[String, Int]"  -> ["String", "Int"]
//   "Result[T, E]"      -> ["T", "E"]   (still parameterized at the use site)
//   "Int"               -> []           (no brackets)
// Respects nesting: `List[Pair[K, V]]` returns ["Pair[K, V]"].
// Used by the v2.4.2 type-substitution pass — when a binding is
// declared `b: Box[Int]`, member-access resolution swaps any `T`
// (from Box's typeParams) for `Int` before returning the field type.
static std::vector<std::string> extractTypeArgs(const std::string& t) {
    std::vector<std::string> out;
    auto open = t.find('[');
    if (open == std::string::npos) return out;
    int depth = 0;
    std::string cur;
    for (size_t i = open + 1; i < t.size(); i++) {
        char c = t[i];
        if (c == '[') { depth++; cur += c; }
        else if (c == ']') {
            if (depth == 0) {
                // Trim leading/trailing whitespace on the final arg.
                size_t a = cur.find_first_not_of(" \t");
                size_t b = cur.find_last_not_of(" \t");
                if (a != std::string::npos) out.push_back(cur.substr(a, b - a + 1));
                return out;
            }
            depth--;
            cur += c;
        }
        else if (c == ',' && depth == 0) {
            size_t a = cur.find_first_not_of(" \t");
            size_t b = cur.find_last_not_of(" \t");
            if (a != std::string::npos) out.push_back(cur.substr(a, b - a + 1));
            cur.clear();
        }
        else { cur += c; }
    }
    // Unterminated — best-effort emit whatever's there.
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// Substitute generic type params with concrete args inside a field
// or return-type string. Walks the string and replaces whole-word
// occurrences of `typeParams[i]` with `typeArgs[i]`. Recursive shapes
// (`List[T]`) are handled because the substitution is textual — the
// `T` inside `List[T]` gets swapped just like a bare `T`. If either
// vector is shorter, only the prefix in common substitutes.
static std::string substituteTypeParams(const std::string& type,
                                        const std::vector<std::string>& typeParams,
                                        const std::vector<std::string>& typeArgs) {
    if (typeParams.empty() || typeArgs.empty()) return type;
    const size_t n = std::min(typeParams.size(), typeArgs.size());
    std::string out = type;
    for (size_t i = 0; i < n; i++) {
        const std::string& from = typeParams[i];
        const std::string& to   = typeArgs[i];
        if (from.empty() || from == to) continue;
        // Whole-word replace (alphanumeric/underscore boundaries) so
        // `T` in `T` matches but `T` in `Tuple` doesn't.
        std::string next;
        size_t i2 = 0;
        while (i2 < out.size()) {
            size_t hit = out.find(from, i2);
            if (hit == std::string::npos) { next.append(out, i2, std::string::npos); break; }
            char before = hit == 0 ? '\0' : out[hit - 1];
            char after  = hit + from.size() < out.size() ? out[hit + from.size()] : '\0';
            auto isWordChar = [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '_';
            };
            next.append(out, i2, hit - i2);
            if (isWordChar(before) || isWordChar(after)) {
                next.append(from);
            } else {
                next.append(to);
            }
            i2 = hit + from.size();
        }
        out = std::move(next);
    }
    return out;
}

// Monomorphization (v3.1.0 pre-pass, full specialization since v6.0.0) ──
//
// Generic structs and top-level generic functions keep their tokens
// (GenericTemplate, captured by the parser). Each concrete
// instantiation — from an annotation (`b: Box[Int]`, rewritten by the
// pre-pass below) or inferred at a call (`Box(42)`, in checkCall) —
// re-parses those tokens with T substituted into `Box__Int`, a full
// copy with methods, which Sema and Codegen then treat as an ordinary
// struct. Specialized methods are checked/compiled on first use
// (monoDeferrable). Tagged unions, which have no template, keep the
// legacy field-only synthesis.

// Strip nullable suffix for register lookups. `Box[Int]?` and
// `Box[Int]` share the same specialized struct — the `?` just
// means the binding can hold null in addition.
static std::string stripNullable(const std::string& t) {
    if (!t.empty() && t.back() == '?') return t.substr(0, t.size() - 1);
    return t;
}

std::string Sema::monoRewriteType(const std::string& type) {
    if (type.find('[') == std::string::npos) return type;
    bool nullable = type.back() == '?';
    std::string q = nullable ? "?" : "";
    std::string t = stripNullable(type);
    auto pos = t.find('[');
    std::string base = t.substr(0, pos);
    auto it = structRegistry.find(base);
    if (it == structRegistry.end() || !it->second || it->second->typeParams.empty())
        return base + q;
    std::vector<std::string> args;
    bool concrete = true;
    for (const auto& a : extractTypeArgs(t)) {
        args.push_back(monoRewriteType(a));
        if (!monoConcreteType(args.back())) concrete = false;
    }
    // `Box[T]` inside a generic body stays as written — inference
    // unifies against it, and the uniform code reads it as `Box`.
    if (!concrete) return type;
    if (it->second->genericTemplate) {
        std::string m = monoInstantiateStruct(base, args);
        return (m.empty() ? base : m) + q;
    }
    // No template (tagged-union parents/variants): legacy field-only
    // synthesis from the pre-pass, when it ran for this pair.
    std::string mangled = base;
    for (const auto& a : args) { mangled += "__"; mangled += a; }
    return (structRegistry.count(mangled) ? mangled : base) + q;
}

bool Sema::monoConcreteType(const std::string& t) const {
    if (t.empty() || t.back() == '?') return false;
    if (t.find('|') != std::string::npos || t.find('[') != std::string::npos ||
        t.rfind("MODULE$", 0) == 0) return false;
    static const std::set<std::string> builtins = {
        "Int", "Double", "Bool", "Char", "String", "List", "Map", "Set",
        "Queue", "Bytes", "Tuple", "Callable", "File"};
    if (builtins.count(t)) return true;
    if (enumRegistry.count(t)) return true;
    auto it = structRegistry.find(t);
    return it != structRegistry.end() && it->second;
}

// Mark freshly re-parsed nodes as specializations of `src`, rewrite their
// annotations (instantiating nested generics), register them if Pass 1
// already ran, and append them to the node list so Pass 2 / Codegen see
// them like any other top-level declaration.
void Sema::monoAdopt(std::vector<std::unique_ptr<Node>>& fresh, Node* src) {
    for (auto& n : fresh) {
        n->isSpecialization = true;
        n->moduleName = src->moduleName;
        n->filePath   = src->filePath;
    }
    for (auto& n : fresh) rewriteTypeAnnotations(n.get());
    for (auto& n : fresh) {
        if (monoPass1Done) registerTopLevel(n.get());
        monoNodes->push_back(std::move(n));
    }
}

std::string Sema::monoInstantiateStruct(const std::string& base,
                                        const std::vector<std::string>& args) {
    auto it = structRegistry.find(base);
    if (it == structRegistry.end() || !it->second) return "";
    StructNode* src = it->second;
    if (!src->genericTemplate || src->typeParams.size() != args.size() || !monoNodes)
        return "";
    std::string mangled = base;
    for (const auto& a : args) { mangled += "__"; mangled += a; }
    if (structRegistry.count(mangled)) return mangled;   // done, or in progress
    if (monoFailed.count(mangled)) return "";
    // Extern-backed generics map methods onto runtime symbols by name;
    // a renamed copy would link against symbols that don't exist.
    for (const auto& tk : src->genericTemplate->tokens)
        if (tk.type == TokenType::EXTERN) { monoFailed.insert(mangled); return ""; }

    auto fresh = src->genericTemplate->instantiate(mangled, args);
    StructNode* spec = nullptr;
    for (auto& n : fresh)
        if (auto* sn = dynamic_cast<StructNode*>(n.get())) if (sn->name == mangled) spec = sn;
    if (!spec) { monoFailed.insert(mangled); return ""; }
    // Register before adopting so self-referential fields
    // (`next: Node[T]?`) resolve to this in-progress specialization.
    // `extend Box { ... }` blocks: instantiate with Box's type params.
    std::vector<std::pair<std::vector<std::unique_ptr<Node>>, FunctionNode*>> extensions;
    for (const auto& [tpl, firstMethod] : monoExtends[base]) {
        GenericTemplate t = *tpl;
        t.typeParams = src->typeParams;
        auto more = t.instantiate(mangled, args);
        if (more.empty()) { monoFailed.insert(mangled); return ""; }
        extensions.push_back({std::move(more), firstMethod});
    }
    structRegistry[mangled] = spec;
    monoOrigin[mangled] = {base, args};
    spec->genericBase = base;
    // User-facing name for type() / messages: `Box[Box[Int]]`.
    spec->genericDisplayName = base + "[";
    for (size_t i = 0; i < args.size(); i++) {
        auto a = structRegistry.find(args[i]);
        std::string shown = (a != structRegistry.end() && a->second &&
                             !a->second->genericDisplayName.empty())
                            ? a->second->genericDisplayName : args[i];
        spec->genericDisplayName += (i ? ", " : "") + shown;
    }
    spec->genericDisplayName += "]";
    monoAdopt(fresh, src);
    for (auto& [nodes, firstMethod] : extensions) monoAdopt(nodes, firstMethod);
    return mangled;
}

std::string Sema::monoInstantiateFunction(FunctionNode* fn,
                                          const std::vector<std::string>& args) {
    if (!fn || !fn->genericTemplate || fn->typeParams.size() != args.size() || !monoNodes)
        return "";
    std::string mangled = fn->name;
    for (const auto& a : args) { mangled += "__"; mangled += a; }
    auto& slot = methodRegistry[""][mangled];
    if (slot) return slot->isSpecialization && slot->moduleName == fn->moduleName ? mangled : "";
    methodRegistry[""].erase(mangled);
    if (monoFailed.count(mangled)) return "";

    auto fresh = fn->genericTemplate->instantiate(mangled, args);
    FunctionNode* spec = nullptr;
    for (auto& n : fresh)
        if (auto* f = dynamic_cast<FunctionNode*>(n.get())) if (f->name == mangled) spec = f;
    if (!spec) { monoFailed.insert(mangled); return ""; }
    monoOrigin[mangled] = {fn->name, args};
    // Register first so a recursive call in the body resolves here.
    methodRegistry[""][mangled] = spec;
    monoAdopt(fresh, fn);
    return mangled;
}

// Bind each type param by unifying declared param types against the
// argument types Sema computed. Fails (→ uniform generic fallback) when a
// param stays unbound, binds to a non-concrete type, or binds twice
// inconsistently (Int vs Double widens to Double).
bool Sema::monoInferArgs(const std::vector<std::string>& typeParams,
                         const std::vector<std::string>& paramTypes,
                         const std::vector<std::string>& argTypes,
                         std::vector<std::string>& out) const {
    std::map<std::string, std::string> bound;
    std::function<bool(const std::string&, const std::string&)> unify =
        [&](const std::string& p, const std::string& a) -> bool {
        if (std::find(typeParams.begin(), typeParams.end(), p) != typeParams.end()) {
            if (!monoConcreteType(a)) return false;
            auto b = bound.find(p);
            if (b == bound.end()) { bound[p] = a; return true; }
            if (b->second == a) return true;
            if ((b->second == "Int" && a == "Double") || (b->second == "Double" && a == "Int")) {
                b->second = "Double"; return true;
            }
            return false;
        }
        auto lb = p.find('[');
        if (lb == std::string::npos || p.back() != ']') return true;   // nothing to bind
        auto o = monoOrigin.find(a);
        if (o == monoOrigin.end() || o->second.first != p.substr(0, lb)) return true;
        auto pArgs = extractTypeArgs(p);
        for (size_t i = 0; i < pArgs.size() && i < o->second.second.size(); i++)
            if (!unify(pArgs[i], o->second.second[i])) return false;
        return true;
    };
    for (size_t i = 0; i < paramTypes.size() && i < argTypes.size(); i++)
        if (!unify(paramTypes[i], argTypes[i])) return false;
    out.clear();
    for (const auto& tp : typeParams) {
        auto b = bound.find(tp);
        if (b == bound.end()) return false;
        out.push_back(b->second);
    }
    return true;
}

void Sema::collectInstantiationsFromType(const std::string& type) {
    if (type.empty()) return;
    std::string t = stripNullable(type);
    auto pos = t.find('[');
    if (pos == std::string::npos) return;
    std::string base = t.substr(0, pos);
    auto args = extractTypeArgs(t);
    // Nested first so `List[Box[Int]]` registers `Box[Int]` before
    // the outer `List[Box[Int]]`.
    for (const auto& a : args) collectInstantiationsFromType(a);
    if (!structRegistry.count(base)) return;
    // Reject if any arg is itself a generic param still in scope.
    // Those instantiations resolve at use sites, not at synthesis.
    for (const auto& a : args) {
        std::string aBase = stripNullable(baseType(a));
        if (isGenericParam(aBase)) return;
    }
    monoInstantiations.insert({base, args});
}

void Sema::collectInstantiationsInNode(Node* n) {
    if (!n) return;
    if (auto* s = dynamic_cast<StructNode*>(n)) {
        for (const auto& f : s->fields) collectInstantiationsFromType(f.type);
        for (const auto& p : s->parents) collectInstantiationsFromType(p);
        return;
    }
    if (auto* f = dynamic_cast<FunctionNode*>(n)) {
        for (const auto& p : f->parameters) collectInstantiationsFromType(p.type);
        collectInstantiationsFromType(f->returnType);
        for (auto& s : f->body) collectInstantiationsInNode(s.get());
        return;
    }
    if (auto* v = dynamic_cast<VarDeclNode*>(n)) {
        collectInstantiationsFromType(v->typeAnnotation);
        if (v->expression) collectInstantiationsInNode(v->expression.get());
        return;
    }
    if (auto* i = dynamic_cast<IfNode*>(n)) {
        for (auto& s : i->thenBranch) collectInstantiationsInNode(s.get());
        for (auto& b : i->elIfBranches) for (auto& s : b.body) collectInstantiationsInNode(s.get());
        for (auto& s : i->elseBranch) collectInstantiationsInNode(s.get());
        return;
    }
    if (auto* w = dynamic_cast<WhileNode*>(n)) {
        for (auto& s : w->body) collectInstantiationsInNode(s.get());
        return;
    }
    if (auto* fr = dynamic_cast<ForNode*>(n)) {
        for (auto& s : fr->body) collectInstantiationsInNode(s.get());
        return;
    }
    if (auto* tc = dynamic_cast<TryCatchNode*>(n)) {
        for (auto& s : tc->tryBlock) collectInstantiationsInNode(s.get());
        for (auto& cb : tc->catchBlocks) for (auto& s : cb.body) collectInstantiationsInNode(s.get());
        for (auto& s : tc->finallyBlock) collectInstantiationsInNode(s.get());
        return;
    }
}

// Walk the AST and rewrite every `StructName[ConcreteArgs]`
// annotation to the mangled name (`StructName__Arg1__Arg2`).
// Only the type-string fields are rewritten; expression bodies
// keep their original types (the synthesised structs see them
// via inheritance and field-type substitution).
void Sema::rewriteTypeAnnotations(Node* n) {
    if (!n) return;
    if (auto* s = dynamic_cast<StructNode*>(n)) {
        for (auto& f : s->fields) f.type = monoRewriteType(f.type);
        for (auto& p : s->parents) p = monoRewriteType(p);
        return;
    }
    if (auto* f = dynamic_cast<FunctionNode*>(n)) {
        for (auto& p : f->parameters) {
            if (p.writtenType.empty()) p.writtenType = p.type;
            p.type = monoRewriteType(p.type);
        }
        if (f->writtenReturnType.empty()) f->writtenReturnType = f->returnType;
        f->returnType = monoRewriteType(f->returnType);
        for (auto& s : f->body) rewriteTypeAnnotations(s.get());
        return;
    }
    if (auto* v = dynamic_cast<VarDeclNode*>(n)) {
        if (v->writtenAnnotation.empty()) v->writtenAnnotation = v->typeAnnotation;
        v->typeAnnotation = monoRewriteType(v->typeAnnotation);
        if (v->expression) rewriteTypeAnnotations(v->expression.get());
        return;
    }
    if (auto* i = dynamic_cast<IfNode*>(n)) {
        for (auto& s : i->thenBranch) rewriteTypeAnnotations(s.get());
        for (auto& b : i->elIfBranches) for (auto& s : b.body) rewriteTypeAnnotations(s.get());
        for (auto& s : i->elseBranch) rewriteTypeAnnotations(s.get());
        return;
    }
    if (auto* w = dynamic_cast<WhileNode*>(n)) {
        for (auto& s : w->body) rewriteTypeAnnotations(s.get());
        return;
    }
    if (auto* fr = dynamic_cast<ForNode*>(n)) {
        for (auto& s : fr->body) rewriteTypeAnnotations(s.get());
        return;
    }
    if (auto* tc = dynamic_cast<TryCatchNode*>(n)) {
        for (auto& s : tc->tryBlock) rewriteTypeAnnotations(s.get());
        for (auto& cb : tc->catchBlocks) for (auto& s : cb.body) rewriteTypeAnnotations(s.get());
        for (auto& s : tc->finallyBlock) rewriteTypeAnnotations(s.get());
        return;
    }
}

void Sema::runMonomorphizePrePass(std::vector<std::unique_ptr<Node>>& nodes) {
    // First pass: build a structRegistry SHADOW so the collector's
    // `structRegistry.count(base)` check sees user structs that
    // haven't been Pass-1-registered yet.
    monoNodes = &nodes;
    for (const auto& n : nodes) {
        if (auto* s = dynamic_cast<StructNode*>(n.get())) {
            structRegistry[s->name] = s;
        } else if (auto* e = dynamic_cast<EnumNode*>(n.get())) {
            enumRegistry[e->name] = e;   // so `Box[Color]` counts as concrete
        } else if (auto* f = dynamic_cast<FunctionNode*>(n.get())) {
            if (f->extendTemplate) monoExtends[f->cls].push_back({f->extendTemplate, f});
        }
    }
    // Second pass: collect every `Foo[Args]` annotation.
    for (const auto& n : nodes) collectInstantiationsInNode(n.get());

    // Third pass: synthesise one specialised StructNode per
    // (StructName, [Args]) pair. Field types get T → Arg
    // substituted; field names are preserved verbatim.
    std::vector<std::unique_ptr<Node>> synthesised;
    for (const auto& inst : monoInstantiations) {
        const std::string& base = inst.first;
        const std::vector<std::string>& args = inst.second;
        std::string mangled = base;
        for (const auto& a : args) { mangled += "__"; mangled += monoRewriteType(a); }
        if (structRegistry.count(mangled)) continue;   // already done
        auto* src = structRegistry[base];
        if (!src) continue;
        if (src->genericTemplate) continue;   // full specialization happens on demand
        if (src->typeParams.size() != args.size()) continue;
        auto spec = std::make_unique<StructNode>();
        spec->name = mangled;
        spec->parents = { base };   // inherit from generic so methods reachable
        spec->line = src->line; spec->col = src->col; spec->filePath = src->filePath;
        for (const auto& f : src->fields) {
            StructField sf;
            sf.name = f.name;
            sf.type = substituteTypeParams(f.type, src->typeParams, args);
            // Recursively mangle nested instantiations in the
            // substituted field type, so `Box[Box[Int]]` ends up
            // with a `value: Box__Int` field that downstream
            // resolution can find.
            sf.type = monoRewriteType(sf.type);
            spec->fields.push_back(std::move(sf));
        }
        structRegistry[mangled] = spec.get();
        synthesised.push_back(std::move(spec));
    }
    for (auto& n : synthesised) nodes.push_back(std::move(n));

    // Fourth pass: rewrite every annotation in the original AST
    // to the mangled form. After this, downstream passes never
    // see `Foo[Args]` again — only concrete `Foo__Args`.
    // Index loop: rewriting can instantiate (and append) specializations.
    for (size_t i = 0; i < nodes.size(); i++) rewriteTypeAnnotations(nodes[i].get());

    // Reset the shadow registry — Pass 1 will repopulate it via
    // its normal walk over the (now-extended) nodes vector.
    structRegistry.clear();
    enumRegistry.clear();
}

// Minimal JSON-string escaper for the NDJSON diagnostics mode. Quotes,
// backslashes, and control bytes get escaped; everything else passes
// through verbatim (we don't try to be Unicode-aware — Quirk file paths
// and error messages are ASCII in practice, and the LSP just feeds the
// string to its JSON parser).
static std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else out += c;
        }
    }
    return out;
}

// One NDJSON record per diagnostic. Goes to stdout so the LSP can read
// line-buffered (`stderr` would buffer differently and complicate
// integration on every editor).
static void emitDiagnosticJson(const char* level, const std::string& msg,
                               const std::string& path, int line, int col,
                               const std::vector<std::string>& suggestions = {}) {
    std::cout << "{\"level\":\"" << level
              << "\",\"msg\":\""  << json_escape(msg)
              << "\",\"path\":\"" << json_escape(path)
              << "\",\"line\":"   << line
              << ",\"col\":"      << col;
    // Stable code (`Q0209`) so editors can show it and link `quirk explain`.
    if (int code = quirk::matchErrorCode(msg); code > 0)
        std::cout << ",\"code\":\"" << quirk::formatCode(code) << "\"";
    if (!suggestions.empty()) {
        std::cout << ",\"suggestions\":[";
        for (size_t i = 0; i < suggestions.size(); i++) {
            if (i) std::cout << ",";
            std::cout << "\"" << json_escape(suggestions[i]) << "\"";
        }
        std::cout << "]";
    }
    std::cout << "}\n";
    std::cout.flush();
}

// Shared formatting helper — prints one error to stderr (or one JSON
// line to stdout when `--diagnostics-json` is on). `suggestions` is
// only consulted by the JSON branch; the human-readable rendering
// adds the suggestions as a follow-up hint line.
static void printSemaError(const std::string& msg, int line, int col,
                           const std::string& path,
                           const std::map<std::string, std::string>& sourceMap,
                           const std::vector<std::string>& suggestions = {}) {
    if (g_diagnostics_json) {
        emitDiagnosticJson("error", msg, path, line, col, suggestions);
        return;
    }
    // Look up a stable error code from the message text — see
    // `src/Core/ErrorCodes.hpp` for the registry. Codes let users
    // `quirk explain Q0100` for a proper docs page rather than
    // reading the terse one-liner.
    std::cerr << quirk::errorTag(msg) << msg << "\n";
    if (line > 0) {
        std::cerr << " --> ";
        if (!path.empty()) std::cerr << path << ":";
        std::cerr << line;
        if (col > 0) std::cerr << ":" << col;
        std::cerr << "\n";
        if (!path.empty() && sourceMap.count(path)) {
            const std::string& src = sourceMap.at(path);
            int cur = 1; std::string lineText;
            std::istringstream ss(src);
            while (std::getline(ss, lineText)) { if (cur++ == line) break; }
            std::string ln = std::to_string(line);
            std::cerr << std::string(ln.size(), ' ') << " |\n";
            std::cerr << ln << " | " << lineText << "\n";
            int off = (col > 1) ? col - 1 : 0;
            std::cerr << std::string(ln.size(), ' ') << " | "
                      << std::string(off, ' ')
                      << "\033[1;33m^--- here\033[0m\n";
        }
    }
    if (!suggestions.empty()) {
        std::cerr << "  hint: did you mean ";
        for (size_t i = 0; i < suggestions.size(); i++) {
            if (i > 0) std::cerr << (i + 1 == suggestions.size() ? " or " : ", ");
            std::cerr << "`" << suggestions[i] << "`";
        }
        std::cerr << "?\n";
    }
    if (line > 0) std::cerr << "\n";
}

std::string Sema::monoDisplay(const std::string& msg) const {
    if (monoOrigin.empty()) return msg;
    // Plain generic expected, specialization given (`expected 'Box' but
    // got 'Box__Int'`): plain `Box` is the untyped generic now, so say how
    // to accept the specialized value.
    std::string hint;
    for (const auto& [spec, origin] : monoOrigin) {
        if (!structRegistry.count(spec)) continue;
        if (msg.find("'" + origin.first + "'") != std::string::npos &&
            msg.find("'" + spec + "'") != std::string::npos) {
            std::string shown = structRegistry.at(spec)->genericDisplayName;
            hint = "\n  hint: plain `" + origin.first + "` is the untyped generic; write `" + shown +
                   "`, or make the function generic: `define f[T](x: " + origin.first + "[T])`";
            break;
        }
    }
    auto isWord = [](char c) { return std::isalnum((unsigned char)c) || c == '_'; };
    std::string out;
    size_t i = 0;
    while (i < msg.size()) {
        if (!isWord(msg[i])) { out += msg[i++]; continue; }
        size_t j = i;
        while (j < msg.size() && isWord(msg[j])) j++;
        std::string word = msg.substr(i, j - i);
        auto o = monoOrigin.find(word);
        if (o != monoOrigin.end()) {
            auto st = structRegistry.find(word);
            if (st != structRegistry.end() && st->second && !st->second->genericDisplayName.empty())
                word = st->second->genericDisplayName;
            else
                word = o->second.first;   // function specialization → its generic name
        }
        out += word;
        i = j;
    }
    // Errors raised while checking a specialization point into the
    // generic's source; say which instantiation failed.
    std::string note;
    if (currentFunctionNode && currentFunctionNode->isSpecialization) {
        const std::string& owner = currentFunctionNode->cls.empty()
            ? currentFunctionNode->name : currentFunctionNode->cls;
        auto st = structRegistry.find(owner);
        auto o = monoOrigin.find(owner);
        std::string shown;
        if (st != structRegistry.end() && st->second && !st->second->genericDisplayName.empty())
            shown = st->second->genericDisplayName;
        else if (o != monoOrigin.end()) {
            shown = o->second.first + "[";
            for (size_t k = 0; k < o->second.second.size(); k++)
                shown += (k ? ", " : "") + o->second.second[k];
            shown += "]";
        }
        if (!shown.empty()) note = "\n  note: while instantiating `" + shown + "`";
    }
    return out + hint + note;
}

bool Sema::addError(ErrorRecord e) {
    // Compare the first line only: specializations add
    // "\n  note: while instantiating `f[Int]`" to the generic's message.
    auto head = [](const std::string& m) { return m.substr(0, m.find('\n')); };
    for (const auto& x : errors)
        if (x.line == e.line && x.col == e.col && x.filePath == e.filePath && head(x.msg) == head(e.msg))
            return false;
    errors.push_back(std::move(e));
    return true;
}

[[noreturn]] void Sema::fatalError(const std::string& rawMsg, int line, int col,
                                    const std::string& filePath) {
    const std::string msg = quirk::displayTypeNames(monoDisplay(rawMsg));
    if (line <= 0 && lastNode && lastNode->line > 0) {
        line = lastNode->line; col = lastNode->col;
    }
    std::string path = (!filePath.empty())                          ? filePath
                     : (lastNode && !lastNode->filePath.empty()) ? lastNode->filePath
                     : currentFilePath;
    // Inside a guarded statement / function: record it and unwind to the
    // guard, which carries on with the next one. Past kMaxErrors, stop.
    if (recoveryDepth > 0 && errors.size() < kMaxErrors) {
        addError({msg, path, line, col, {}});
        throw SemaAbort{};
    }
    // Flush accumulated warnings + errors first (a warning often explains
    // the fatal error, e.g. stdlib-type shadowing), then print this one and exit
    if (!warnings.empty()) flushWarnings();
    flushErrors();
    printSemaError(msg, line, col, path, sourceMap);
    exit(1);
}

void Sema::reportError(const std::string& msg, int line, int col,
                       const std::string& filePath) {
    if (line <= 0 && lastNode && lastNode->line > 0) {
        line = lastNode->line; col = lastNode->col;
    }
    std::string path = (!filePath.empty())                          ? filePath
                     : (lastNode && !lastNode->filePath.empty()) ? lastNode->filePath
                     : currentFilePath;
    addError({quirk::displayTypeNames(monoDisplay(msg)), path, line, col, {}});
}

void Sema::reportError(const std::string& msg,
                       const std::vector<std::string>& suggestions,
                       int line, int col,
                       const std::string& filePath) {
    if (line <= 0 && lastNode && lastNode->line > 0) {
        line = lastNode->line; col = lastNode->col;
    }
    std::string path = (!filePath.empty())                          ? filePath
                     : (lastNode && !lastNode->filePath.empty()) ? lastNode->filePath
                     : currentFilePath;
    addError({quirk::displayTypeNames(monoDisplay(msg)), path, line, col, suggestions});
}

// Damerau-Levenshtein distance — counts single-char transpositions as
// one edit instead of two (plain Levenshtein would score `gte` vs
// `get` as distance 2, missing the common keyboard-finger-swap typo).
// Uses a three-row DP so transpositions across positions i-2/j-2 are
// in scope; the matrix is small enough (identifier names rarely
// exceed ~30 chars) that the allocation cost is irrelevant.
static size_t editDistance(const std::string& a, const std::string& b) {
    if (a.empty()) return b.size();
    if (b.empty()) return a.size();
    size_t na = a.size(), nb = b.size();
    std::vector<std::vector<size_t>> d(na + 1, std::vector<size_t>(nb + 1));
    for (size_t i = 0; i <= na; i++) d[i][0] = i;
    for (size_t j = 0; j <= nb; j++) d[0][j] = j;
    for (size_t i = 1; i <= na; i++) {
        for (size_t j = 1; j <= nb; j++) {
            size_t cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
            d[i][j] = std::min({d[i - 1][j] + 1,
                                d[i][j - 1] + 1,
                                d[i - 1][j - 1] + cost});
            if (i >= 2 && j >= 2 &&
                a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1]) {
                d[i][j] = std::min(d[i][j], d[i - 2][j - 2] + 1);
            }
        }
    }
    return d[na][nb];
}

std::vector<std::string> Sema::suggestNames(const std::string& query, size_t maxN) {
    // Distance cutoff scales with name length: short typos (1 char)
    // shouldn't admit 2-edit "matches"; long names get a little more
    // slack. Pinning at 2 keeps the "did you mean Direction" for
    // `print` confusion in check.
    const size_t cutoff = std::min<size_t>(query.size() <= 4 ? 1 : 2, 2);

    std::vector<std::pair<size_t, std::string>> scored;
    auto consider = [&](const std::string& candidate) {
        if (candidate.empty() || candidate == query) return;
        size_t d = editDistance(query, candidate);
        if (d <= cutoff) scored.push_back({d, candidate});
    };

    // Local scopes — params + locals in the current function.
    for (const auto& scope : scopeStack)
        for (const auto& kv : scope) consider(kv.first);
    // Globals + module aliases.
    for (const auto& kv : globalSymbols) consider(kv.first);
    for (const auto& kv : globalModuleAliases) consider(kv.first);
    // Registries.
    for (const auto& kv : structRegistry) consider(kv.first);
    for (const auto& kv : enumRegistry) consider(kv.first);
    for (const auto& kv : interfaceRegistry) consider(kv.first);
    // Top-level module functions live under structRegistry[""] in
    // practice, but the method registry also holds them under the
    // empty class slot. Iterate both for safety.
    for (const auto& cls : methodRegistry)
        for (const auto& kv : cls.second)
            consider(kv.first);
    // Module-level constants like `PI := 3.14`.
    for (const auto& kv : moduleConstRegistry) consider(kv.first);

    // Dedup + sort by distance.
    std::sort(scored.begin(), scored.end());
    std::vector<std::string> out;
    std::set<std::string> seen;
    for (const auto& kv : scored) {
        if (seen.insert(kv.second).second) out.push_back(kv.second);
        if (out.size() >= maxN) break;
    }
    return out;
}

// Top-N closest member names (fields + methods) on `structName` to
// `query`. Walks the parent chain so inherited members are eligible.
// Used by the member-not-found error path to turn "no member 'fls'
// on List" into "did you mean `filter`?".
std::vector<std::string> Sema::suggestMembers(const std::string& structName,
                                              const std::string& query,
                                              size_t maxN) {
    const size_t cutoff = std::min<size_t>(query.size() <= 4 ? 1 : 2, 2);
    std::vector<std::pair<size_t, std::string>> scored;
    std::set<std::string> visited;

    std::function<void(const std::string&)> walk = [&](const std::string& sn) {
        if (visited.count(sn)) return;
        visited.insert(sn);
        auto sIt = structRegistry.find(sn);
        if (sIt == structRegistry.end()) return;
        StructNode* st = sIt->second;
        // Fields: take the bare name (the field type isn't part of
        // what the user typed).
        for (const auto& f : st->fields) {
            if (f.name.empty() || f.name == query) continue;
            size_t d = editDistance(query, f.name);
            if (d <= cutoff) scored.push_back({d, f.name});
        }
        // Methods: registered under `methodRegistry[sn]` keyed by
        // mangled name `<sn>_<method>` or `<sn>__<dunder>`. Strip
        // the prefix to recover the bare method the user types.
        auto mIt = methodRegistry.find(sn);
        if (mIt != methodRegistry.end()) {
            for (const auto& kv : mIt->second) {
                const std::string& full = kv.first;
                std::string bare = full;
                if (bare.rfind(sn + "__", 0) == 0) bare = bare.substr(sn.size() + 1); // dunder
                else if (bare.rfind(sn + "_", 0) == 0) bare = bare.substr(sn.size() + 1);
                if (bare.empty() || bare == query) continue;
                size_t d = editDistance(query, bare);
                if (d <= cutoff) scored.push_back({d, bare});
            }
        }
        // Walk parents (single-line; multi-parent is fine, we dedup).
        for (const auto& p : st->parents) walk(p);
    };
    walk(structName);

    std::sort(scored.begin(), scored.end());
    std::vector<std::string> out;
    std::set<std::string> seen;
    for (const auto& kv : scored) {
        if (seen.insert(kv.second).second) out.push_back(kv.second);
        if (out.size() >= maxN) break;
    }
    return out;
}

// Top-N closest top-level functions in a specific module by edit
// distance. Walks `methodRegistry[""]` (the top-level slot) and
// keeps candidates whose owning FunctionNode->moduleName matches
// `modName`. Used by the `module 'X' has no function 'Y'` path to
// surface `net.gte(...)` → `did you mean 'get'?`.
std::vector<std::string> Sema::suggestModuleFunctions(
        const std::string& modName, const std::string& query, size_t maxN) {
    const size_t cutoff = std::min<size_t>(query.size() <= 4 ? 1 : 2, 2);
    // Match by package prefix the same way lookupTopLevel does:
    // `modName` is what the user typed (e.g. `net`), candidate
    // FunctionNodes have canonical module names like `net.http`.
    auto pkgOf = [](const std::string& m) -> std::string {
        auto dot = m.find('.');
        return dot == std::string::npos ? m : m.substr(0, dot);
    };
    std::vector<std::pair<size_t, std::string>> scored;
    auto top = methodRegistry.find("");
    if (top != methodRegistry.end()) {
        for (const auto& kv : top->second) {
            if (kv.first.empty() || kv.first == query) continue;
            FunctionNode* fn = kv.second;
            if (!fn) continue;
            if (fn->moduleName != modName && pkgOf(fn->moduleName) != modName)
                continue;
            size_t d = editDistance(query, kv.first);
            if (d <= cutoff) scored.push_back({d, kv.first});
        }
    }
    std::sort(scored.begin(), scored.end());
    std::vector<std::string> out;
    std::set<std::string> seen;
    for (const auto& kv : scored) {
        if (seen.insert(kv.second).second) out.push_back(kv.second);
        if (out.size() >= maxN) break;
    }
    return out;
}

// Top-N closest enum-variant names by edit distance. Used by the
// `'X' is not a variant of enum 'Y'` path so `Color.Reed` surfaces
// `did you mean 'Red'?`.
std::vector<std::string> Sema::suggestEnumVariants(
        const std::string& enumName, const std::string& query, size_t maxN) {
    const size_t cutoff = std::min<size_t>(query.size() <= 4 ? 1 : 2, 2);
    auto it = enumRegistry.find(enumName);
    if (it == enumRegistry.end()) return {};
    std::vector<std::pair<size_t, std::string>> scored;
    for (const auto& v : it->second->variants) {
        if (v.empty() || v == query) continue;
        size_t d = editDistance(query, v);
        if (d <= cutoff) scored.push_back({d, v});
    }
    std::sort(scored.begin(), scored.end());
    std::vector<std::string> out;
    std::set<std::string> seen;
    for (const auto& kv : scored) {
        if (seen.insert(kv.second).second) out.push_back(kv.second);
        if (out.size() >= maxN) break;
    }
    return out;
}

// Format a `did you mean` hint to append to a fatalError message.
// Empty string when no suggestions match, so the caller can blindly
// concatenate without branching.
static std::string formatHint(const std::vector<std::string>& suggestions) {
    if (suggestions.empty()) return "";
    std::string out = "\n  hint: did you mean ";
    for (size_t i = 0; i < suggestions.size(); i++) {
        if (i > 0) out += (i + 1 == suggestions.size() ? " or " : ", ");
        out += "`";
        out += suggestions[i];
        out += "`";
    }
    out += "?";
    return out;
}

void Sema::flushErrors() {
    for (auto& e : errors)
        printSemaError(e.msg, e.line, e.col, e.filePath, sourceMap, e.suggestions);
    errors.clear();
}

void Sema::reportWarning(const std::string& msg, int line, int col,
                         const std::string& filePath) {
    if (line <= 0 && lastNode && lastNode->line > 0) {
        line = lastNode->line; col = lastNode->col;
    }
    // Specializations re-check user code the generic already reported on.
    if (currentFunctionNode && currentFunctionNode->isSpecialization) return;
    std::string path = (!filePath.empty())                             ? filePath
                     : (lastNode && !lastNode->filePath.empty()) ? lastNode->filePath
                     : currentFilePath;
    warnings.push_back({quirk::displayTypeNames(msg), path, line, col});
}

void Sema::flushWarnings() {
    for (auto& w : warnings)
        std::cerr << "\033[1;33m[WARNING]\033[0m " << w.msg
                  << "\n --> " << w.filePath << ":" << w.line << ":" << w.col << "\n";
    warnings.clear();
}

bool Sema::monoDeferrable(FunctionNode* f) {
    if (!f || !f->isSpecialization || f->cls.empty()) return false;
    if (f->name == f->cls + "__init") return false;
    std::string prefix = f->cls + "_";
    std::string raw = f->name.rfind(prefix, 0) == 0 ? f->name.substr(prefix.size()) : f->name;
    if (raw.rfind("__", 0) == 0) return false;            // dunder: implicit uses
    auto st = structRegistry.find(f->cls);
    if (st != structRegistry.end() && st->second) {
        for (const auto& ifaceName : st->second->interfaces) {
            auto it = interfaceRegistry.find(ifaceName);
            if (it == interfaceRegistry.end()) continue;
            for (const auto& m : it->second->methods) {
                std::string mr = m->name.substr(m->name.find('_') + 1);
                if (mr == raw) return false;              // interface implementation
            }
        }
    }
    return true;
}

// Pass-1 registration of one top-level node. Also called for
// monomorphized specializations created after Pass 1 (monoAdopt).
void Sema::registerTopLevel(Node* node)
{
        if (auto s = dynamic_cast<StructNode *>(node))
        {
            // A user type named like a stdlib one (`type Result = Ok | Err`)
            // replaces it globally — the stdlib's own methods on it
            // (typing's `extend Result`) then fail type-checking with a
            // confusing error inside the package. Warn at the user's decl.
            auto prev = structRegistry.find(s->name);
            if (prev != structRegistry.end() && prev->second && prev->second != s &&
                !s->isSpecialization) {
                auto isStd = [](const std::string& m) {
                    return m.rfind("typing", 0) == 0 || m.rfind("core", 0) == 0;
                };
                bool prevStd = isStd(prev->second->moduleName), curStd = isStd(s->moduleName);
                if (prevStd != curStd) {
                    StructNode* user = curStd ? prev->second : s;
                    StructNode* lib  = curStd ? s : prev->second;
                    reportWarning("type '" + user->name + "' shadows '" + lib->name + "' from '" +
                                  lib->moduleName + "'; stdlib code using it may fail to "
                                  "type-check. Rename this type.",
                                  user->line, user->col, user->filePath);
                }
            }
            structRegistry[s->name] = s;
        }
        else if (auto iface = dynamic_cast<InterfaceNode*>(node))
        {
            interfaceRegistry[iface->name] = iface;
        }
        else if (auto f = dynamic_cast<FunctionNode *>(node))
        {
            if (f->returnType.empty())
                f->returnType = "auto";
            if (monoPass1Done && !scopeStack.empty())
                scopeStack.front()[f->name] = VarInfo{f->returnType, false, false, false, currentFilePath};
            else
                defineVariable(f->name, f->returnType);
            if (!f->cls.empty())
                methodRegistry[f->cls][f->name] = f;
            else {
                // For top-level functions: keep the existing
                // single-FunctionNode pointer for the 99% case where
                // a name is unique. When a second package defines
                // the same name (e.g. `html.input` after
                // `console.input` is loaded), promote both into the
                // overloads side-table so the call-site can pick by
                // module visibility.
                auto& slot = methodRegistry[""][f->name];
                if (slot && slot->moduleName != f->moduleName) {
                    auto& cands = topLevelOverloads[f->name];
                    if (cands.empty()) cands.push_back(slot);
                    // Avoid duplicate registration on Sema re-runs.
                    bool already = false;
                    for (auto* c : cands) if (c == f) { already = true; break; }
                    if (!already) cands.push_back(f);
                }
                slot = f;
            }
        }
        else if (auto e = dynamic_cast<EnumNode*>(node)) {
            enumRegistry[e->name] = e;
        }
        else if (auto tu = dynamic_cast<TaggedUnionDeclNode*>(node)) {
            // Variants were already desugared to StructNodes at parse
            // time; here we just record the union → variant-set mapping
            // for the exhaustiveness check in checkStatement(MatchNode).
            std::vector<std::string> names;
            names.reserve(tu->variants.size());
            for (const auto& v : tu->variants) names.push_back(v.name);
            taggedUnionVariants[tu->name] = std::move(names);
        }
        else if (auto v = dynamic_cast<VarDeclNode*>(node)) {
            // Top-level `NAME := value` bindings — track them so
            // `from M use { NAME }` can resolve them across modules.
            // The LHS is a LiteralNode whose value is the name.
            if (auto* lhs = dynamic_cast<LiteralNode*>(v->lhs.get())) {
                moduleConstRegistry[lhs->value] = v;
            }
        }
    }

bool Sema::analyze(std::vector<std::unique_ptr<Node>> &nodes)
{
    if (scopeStack.empty())
        enterScope();

    // Pass 0: Register Global Module Aliases (Synchronized with Codegen)
    for (const auto &node : nodes) {
        if (auto use = dynamic_cast<UseNode*>(node.get())) {
            if (use->filterList.empty()) {
                std::string alias = use->moduleName;
                size_t lastDot = alias.rfind('.');
                if (lastDot == std::string::npos) lastDot = alias.rfind('/');
                if (lastDot != std::string::npos) alias = alias.substr(lastDot + 1);
                globalModuleAliases[alias] = "MODULE$" + use->moduleName;
            }
        }
    }

    // Register built-in Type struct (used by self.__class)
    static StructNode builtinTypeNode;
    if (builtinTypeNode.name.empty()) {
        builtinTypeNode.name = "Type";
        StructField nf; nf.name = "name";   nf.type = "String";
        StructField pf; pf.name = "parent"; pf.type = "String";
        builtinTypeNode.fields.push_back(std::move(nf));
        builtinTypeNode.fields.push_back(std::move(pf));
    }
    if (!structRegistry.count("Type")) structRegistry["Type"] = &builtinTypeNode;

    // Pass 0 (v3.1.0): Monomorphize `StructName[ConcreteArgs]`
    // annotations into synthesised specialised structs. After this
    // runs, Pass 1 + downstream see only concrete struct names —
    // no `Foo[Bar]` references survive in type annotations.
    runMonomorphizePrePass(nodes);

    // Pass 1: Register Structs, Interfaces, and Signatures
    for (const auto &node : nodes) registerTopLevel(node.get());
    monoPass1Done = true;

    // A function defined twice in one file: the later one silently replaced
    // the earlier — calls checked against one signature and compiled
    // against the other ("malformed IR", or a wrong arity error). Say so.
    {
        std::map<std::pair<std::string, std::string>, FunctionNode*> seenFns;
        for (const auto& node : nodes) {
            auto* f = dynamic_cast<FunctionNode*>(node.get());
            if (!f || !f->cls.empty() || f->isExtern || f->isDecoratorWrapper || f->filePath.empty() || f->line <= 0)
                continue;
            auto [it, fresh] = seenFns.insert({{f->filePath, f->name}, f});
            if (!fresh && it->second->line != f->line)
                reportError("'" + f->name + "' is defined twice in this file (first at line " +
                            std::to_string(it->second->line) + "): rename one", f->line, f->col, f->filePath);
        }
    }

    // A field inferred from `self.x = ...` in a subclass's __init that a
    // parent already declares is the parent's field, not a second one —
    // it had type Any and shadowed the parent's (`self.expand = n == 0`
    // in a Widget subclass made every untyped `w.expand` read Any).
    for (auto& [sName, sNode] : structRegistry) {
        if (!sNode) continue;
        auto& fs = sNode->fields;
        fs.erase(std::remove_if(fs.begin(), fs.end(), [&](const StructField& f) {
            if (!f.implicit) return false;
            std::function<bool(const std::string&)> inParents = [&](const std::string& st) -> bool {
                auto it = structRegistry.find(st);
                if (it == structRegistry.end() || !it->second) return false;
                for (const auto& p : it->second->parents) {
                    auto pit = structRegistry.find(p);
                    if (pit == structRegistry.end() || !pit->second) continue;
                    for (const auto& pf : pit->second->fields)
                        if (pf.name == f.name) return true;
                    if (inParents(p)) return true;
                }
                return false;
            };
            return inParents(sName);
        }), fs.end());
    }

    // A declared field a parent already has: the same type — one field, the
    // parent's (the child's declaration dropped); another type — an error. It was
    // checked as the child's and compiled as the parent's: `background: Int`
    // in a ui.Column (whose `background` is a Bool) made a `?:` of it crash
    // LLVM ("All operands to PHI node must be the same type") and its reads
    // the parent's Bool.
    for (auto& [sName, sNode] : structRegistry) {
        if (!sNode || sNode->parents.empty()) continue;
        std::function<const StructField*(const std::string&, const std::string&, std::string&)> inherited =
            [&](const std::string& st, const std::string& field, std::string& owner) -> const StructField* {
                auto it = structRegistry.find(st);
                if (it == structRegistry.end() || !it->second) return nullptr;
                for (const auto& p : it->second->parents) {
                    auto pit = structRegistry.find(p);
                    if (pit == structRegistry.end() || !pit->second) continue;
                    for (const auto& pf : pit->second->fields)
                        if (pf.name == field) {
                            owner = p;
                            return &pf;
                        }
                    if (const StructField* got = inherited(p, field, owner)) return got;
                }
                return nullptr;
            };
        auto& fs = sNode->fields;
        fs.erase(std::remove_if(fs.begin(), fs.end(), [&](const StructField& f) {
            if (f.implicit) return false;
            std::string owner;
            const StructField* pf = inherited(sName, f.name, owner);
            if (!pf) return false;
            if (pf->type == f.type) return true;                                  // (the parent's field: one slot)
            reportError("struct " + sName + ": its field '" + f.name + ": " + f.type + "' is already " + owner +
                        "'s, a " + pf->type + ": rename it", sNode->line, sNode->col, sNode->filePath);
            return false;
        }), fs.end());
    }

    // A generic's type parameter named like a declared struct / enum —
    // `type Result[T, E]` with a user `struct E` — would resolve to that
    // type: Err.error was laid out as an `E*` and `e.error.str()` failed
    // ("Unknown method 'E.str'"). Inside its generic the parameter is
    // type-erased, so spell it `Any` there (fields, and the parameter /
    // return types of the generic's methods). Non-colliding parameters are
    // left alone.
    {
        auto erase = [](const std::string& t, const std::set<std::string>& ps) -> std::string {
            if (ps.count(t)) return "Any";
            if (!t.empty() && t.back() == '?' && ps.count(t.substr(0, t.size() - 1))) return "Any";
            return t;
        };
        std::map<std::string, std::set<std::string>> erased;
        for (auto& [sName, sNode] : structRegistry) {
            if (!sNode || sNode->typeParams.empty()) continue;
            std::set<std::string> hit;
            for (const auto& tp : sNode->typeParams)
                if (structRegistry.count(tp) || enumRegistry.count(tp)) hit.insert(tp);
            if (hit.empty()) continue;
            erased[sName] = hit;
            for (auto& f : sNode->fields) f.type = erase(f.type, hit);
        }
        if (!erased.empty())
            for (const auto& node : nodes)
                if (auto fn = dynamic_cast<FunctionNode*>(node.get())) {
                    auto it = erased.find(fn->cls);
                    if (it == erased.end()) continue;
                    for (auto& prm : fn->parameters) prm.type = erase(prm.type, it->second);
                    fn->returnType = erase(fn->returnType, it->second);
                }
    }

    // Pass 2: Analyze Bodies
    enterScope();

    // Index loop: checking a call can instantiate (and append) a
    // generic specialization, which then gets checked here too.
    size_t nodeIdxTail = 0;
    for (size_t nodeIdx = 0; nodeIdx < nodes.size(); nodeIdx++, nodeIdxTail = nodeIdx)
    {
        Node* node = nodes[nodeIdx].get();
        std::string mod = node->moduleName;
        if (moduleVisibility.find(mod) == moduleVisibility.end())
        {
            moduleVisibility[mod].visibleModules.insert("typing");
        }

        // Validate inheritance tree and interface conformance for structs
        if (auto s = dynamic_cast<StructNode*>(node)) {
            std::vector<std::string> structParents;
            for (const std::string& parentName : s->parents) {
                if (interfaceRegistry.count(parentName)) {
                    // It's an interface — record conformance and check it
                    s->interfaces.push_back(parentName);
                    checkInterfaceConformance(s, interfaceRegistry[parentName]);
                } else if (!structRegistry.count(parentName)) {
                    std::string msg = "struct '" + s->name + "' inherits from undefined type '" + parentName + "'";
                    msg += formatHint(suggestNames(parentName));
                    fatalError(msg, s->line, s->col, s->filePath);
                } else {
                    structParents.push_back(parentName);
                }
            }
            s->parents = structParents; // keep only struct parents (not interfaces)

            // Validate generic where constraints: each bound must name an interface, not a struct
            for (const auto& [typeVar, bounds] : s->genericConstraints) {
                for (const auto& bound : bounds) {
                    if (structRegistry.count(bound) && !interfaceRegistry.count(bound)) {
                        reportWarning(
                            "generic constraint '" + bound + "' is a concrete type, not an interface. "
                            "Use an interface or remove the constraint and use '" + bound + "' directly.",
                            s->line, s->col, s->filePath);
                    } else if (!interfaceRegistry.count(bound) && bound != "Any" && bound != "Primitive") {
                        reportWarning(
                            "generic constraint '" + bound + "' is not a known interface.",
                            s->line, s->col, s->filePath);
                    }
                }
            }
        }

        if (!node->filePath.empty()) currentFilePath = node->filePath;

        if (auto f = dynamic_cast<FunctionNode *>(node))
        {
            if (monoDeferrable(f) && !monoUsed.count(f)) continue;   // checked on first use
            if (f->isSpecialization) monoChecked.insert(f);
            recoverable([&] { checkFunction(f); });
        }
        else if (auto use = dynamic_cast<UseNode *>(node))
        {
            recoverable([&] { checkUse(use); });
        }
        else if (dynamic_cast<InterfaceNode*>(node))
        {
            // Interface declarations are compile-time only — no body to check
        }
        else if (!dynamic_cast<StructNode *>(node))
        {
            checkStatement(node);
        }
    }
    // Drain specialized methods that became used after the loop passed
    // them (a later method's body called them). Checking one can create
    // or use more, so repeat until nothing new appears.
    for (bool progress = true; progress; ) {
        progress = false;
        std::vector<FunctionNode*> todo;
        for (auto* f : monoUsed) if (!monoChecked.count(f)) todo.push_back(f);
        for (auto* f : todo) {
            monoChecked.insert(f);
            checkFunction(f);
            progress = true;
        }
        // Specializations appended while draining: check them too.
        for (; nodeIdxTail < nodes.size(); nodeIdxTail++) {
            if (auto f = dynamic_cast<FunctionNode*>(nodes[nodeIdxTail].get())) {
                if (monoDeferrable(f) && !monoUsed.count(f)) continue;
                if (monoChecked.insert(f).second) { checkFunction(f); progress = true; }
            }
        }
    }
    // Never-used specialized methods are dropped so Codegen doesn't emit
    // (possibly ill-typed) bodies for them.
    nodes.erase(std::remove_if(nodes.begin(), nodes.end(), [&](const std::unique_ptr<Node>& n) {
        auto* f = dynamic_cast<FunctionNode*>(n.get());
        return f && monoDeferrable(f) && !monoChecked.count(f);
    }), nodes.end());

    exitScope();
    if (!warnings.empty()) flushWarnings();
    if (!errors.empty()) {
        flushErrors();
        return false;
    }
    return true;
}

void Sema::checkUse(UseNode *node)
{
    std::string sourceModule = static_cast<Node *>(node)->moduleName;
    VisibilityContext &ctx = moduleVisibility[sourceModule];

    if (!node->filterList.empty())
    {
        for (size_t i = 0; i < node->filterList.size(); i++)
        {
            const std::string& item = node->filterList[i];
            const std::string localName =
                (i < node->filterAliases.size() && !node->filterAliases[i].empty())
                    ? node->filterAliases[i]
                    : item;

            bool found = structRegistry.count(item) || methodRegistry[""].count(item)
                      || interfaceRegistry.count(item) || enumRegistry.count(item)
                      || moduleConstRegistry.count(item);
            if (!found) {
                // Look across every registered symbol for a close
                // match. We don't have a per-module index, so this is
                // suggestNames-flavored — `from sys use { argz }`
                // will pick up `argv` because it's the closest known
                // global; `from typing use { Lest }` finds `List`.
                std::string msg = "module '" + node->moduleName +
                                  "' does not export symbol '" + item + "'";
                msg += formatHint(suggestNames(item));
                fatalError(msg, node->line, node->col, node->filePath);
            }
            // The user-visible name in this module is `localName`
            // (either the bare import or the explicit `as` alias).
            // visibleSymbols tracks the local name for visibility
            // checks; importAliases records the alias → source
            // mapping so lookupTopLevel can dereference at
            // call-site resolution time.
            ctx.visibleSymbols.insert(localName);
            ctx.visibleSymbolSources[localName] = node->resolvedModule.empty() ? node->moduleName : node->resolvedModule;
            if (localName != item) {
                ctx.importAliases[localName] = item;
            }
        }
    }
    else
    {
        std::string alias = node->alias;
        if (alias.empty()) {
            alias = node->moduleName;
            size_t lastDot = alias.rfind('.');
            if (lastDot == std::string::npos) lastDot = alias.rfind('/');
            if (lastDot != std::string::npos) alias = alias.substr(lastDot + 1);
        }

        defineVariable(alias, "MODULE$" + node->moduleName);
        ctx.moduleAliases.insert(alias);

        std::string modName = node->moduleName;
        std::replace(modName.begin(), modName.end(), '/', '.');
        ctx.visibleModules.insert(modName);
    }
}

// The module the code being checked belongs to: the current function's, or
// for top-level code, the file's (an imported router.qk's globals are not
// in `main`).
std::string Sema::contextModuleName() const
{
    if (currentFunctionNode) return currentFunctionNode->moduleName;
    return topLevelModule;
}

bool Sema::isVisible(const std::string &name, const std::string &symbolModule, const std::string &currentModule)
{
    if (currentModule != "main")
        return true;
    // A per-module internal type name (`Button_in_ui`, or a specialization
    // `Box_in_shapes__Int`) only appears where the driver resolved it
    // through this file's imports (Compiler.cpp, planTypeRewrites).
    if (quirk::typeDisplayNames().count(name.substr(0, name.find("__"))))
        return true;
    if (symbolModule.find("typing") == 0 || symbolModule.find("core") == 0)
        return true;
    if (symbolModule == currentModule)
        return true;

    if (moduleVisibility.count(currentModule))
    {
        const auto &ctx = moduleVisibility[currentModule];
        if (ctx.visibleModules.count(symbolModule))
            return true;
        if (ctx.visibleSymbols.count(name))
            return true;
    }
    return false;
}

void Sema::checkInterfaceConformance(StructNode* s, InterfaceNode* iface) {
    for (const auto& method : iface->methods) {
        // method->name is already mangled as "InterfaceName_methodName"
        // For the struct, the method would be "StructName_methodName"
        std::string rawName = method->name;
        // Strip the interface prefix to get the raw method name
        if (rawName.size() > iface->name.size() + 1)
            rawName = rawName.substr(iface->name.size() + 1);
        std::string structMethodName = s->name + "_" + rawName;

        bool found = methodRegistry.count(s->name) &&
                     methodRegistry[s->name].count(structMethodName);
        if (!found) {
            reportError("struct '" + s->name + "' does not implement interface method '" +
                        rawName + "' (required by '" + iface->name + "')",
                        s->line, s->col, s->filePath);
        }
    }
    // Also check inherited interface methods
    for (const auto& ext : iface->extends) {
        if (interfaceRegistry.count(ext))
            checkInterfaceConformance(s, interfaceRegistry[ext]);
    }
}

void Sema::checkFunction(FunctionNode *f)
{
    // Abstract interface method signatures have no body to check
    if (f->isAbstract) return;

    std::string prevClass = currentClass;
    FunctionNode *prevFunc = currentFunctionNode;
    std::string prevScope = currentScope;

    currentClass = f->cls;
    currentFunctionNode = f;
    if (!f->filePath.empty()) currentFilePath = f->filePath;

    // Track scope for the usage table. We use the function's
    // demangled raw name when it's a method so usages match the same
    // `scope` key that `--symbols-json` emits for the decl.
    if (!f->cls.empty()) {
        if (f->name == f->cls + "__init")                currentScope = "__init";
        else if (f->name.rfind(f->cls + "_", 0) == 0)    currentScope = f->name.substr(f->cls.size() + 1);
        else                                              currentScope = f->name;
    } else {
        currentScope = f->name;
    }

    // Push generic type params as type aliases for "Any" so that annotations
    // like `item: T` and `-> T` are accepted without "unknown type" errors.
    std::vector<std::string> pushedParams;
    auto pushTypeParam = [&](const std::string& tp) {
        if (!typeAliases.count(tp)) {
            typeAliases[tp] = "Any";
            pushedParams.push_back(tp);
        }
    };
    for (const auto& tp : f->typeParams) pushTypeParam(tp);
    // Also push the enclosing struct's type params (e.g. T in struct Stack[T])
    if (!f->cls.empty() && structRegistry.count(f->cls))
        for (const auto& tp : structRegistry[f->cls]->typeParams) pushTypeParam(tp);

    // Validate generic where constraints: each bound must name an interface, not a struct
    for (const auto& [typeVar, bounds] : f->genericConstraints) {
        for (const auto& bound : bounds) {
            if (structRegistry.count(bound) && !interfaceRegistry.count(bound)) {
                reportWarning(
                    "generic constraint '" + bound + "' is a concrete type, not an interface. "
                    "Use an interface or remove the constraint and use '" + bound + "' directly.",
                    f->line, f->col, f->filePath);
            } else if (!interfaceRegistry.count(bound) && bound != "Any" && bound != "Primitive") {
                reportWarning(
                    "generic constraint '" + bound + "' is not a known interface.",
                    f->line, f->col, f->filePath);
            }
        }
    }

    enterScope();
    int prevFnScopeBase = fnScopeBase;
    fnScopeBase = (int)scopeStack.size() - 1;          // (its parameters and locals: here and above)

    if (!f->cls.empty() && !f->isStatic)
        defineVariable("self", f->cls, false, true);
    // Type-alias substitution on parameter + return types (v3.14.0).
    // Mirrors the checkVarDecl path from v3.12.0: rewrite the
    // declared type in-place on the FunctionNode so Codegen reads the
    // canonical type when emitting function signatures and uses.
    // Without this, `define dup(xs: IntList) -> IntList` parameters
    // bind under the literal "IntList" alias name, downstream method
    // dispatch falls back to Any, and the LLVM body materialises as
    // garbage (List append failing silently, return values dropping
    // to 0, etc.).
    for (auto &param : f->parameters) {
        if (param.type.empty()) continue;
        std::string base = baseType(param.type);
        auto aIt = typeAliases.find(base);
        if (aIt != typeAliases.end() && aIt->second != "Any") {
            param.type = aIt->second;
        }
    }
    {
        std::string base = baseType(f->returnType);
        auto aIt = typeAliases.find(base);
        if (aIt != typeAliases.end() && aIt->second != "Any") {
            f->returnType = aIt->second;
        }
    }
    for (const auto &param : f->parameters)
        {
            std::string pt = param.type.empty() ? "Any" : param.type;
            if (pt == "List" && !listElemStruct(param.writtenType).empty()) pt = param.writtenType;
            defineVariable(param.name, pt, false, true);
        }

    // Type-check default values against the declared parameter type.
    // A mismatched default (`raw: Int = "Hello"`) used to slip past
    // Sema and surface as an LLVM verifier abort in Codegen when the
    // default expression's value type didn't fit the function param
    // slot — fuzz #1 of v3.1.1 (`bitcast i8* to %String*` passed into
    // an i32 slot). Catching it here turns the ICE into a clean
    // Sema rejection.
    for (const auto& param : f->parameters) {
        if (!param.defaultValue || param.type.empty()) continue;
        std::string dt = checkExpression(param.defaultValue.get());
        if (dt.empty() || dt == "unknown") continue;
        if (!isCompatibleTypes(param.type, dt)) {
            fatalError("default value for parameter '" + param.name +
                       "' has type '" + dt + "' but parameter is declared '" +
                       param.type + "'",
                       f->line, f->col, f->filePath);
        }
    }

    if (f->whereClause)
        checkExpression(f->whereClause.get());

    if (!f->isExtern)
    {
        for (const auto &statement : f->body)
        {
            checkStatement(statement.get());
        }
    }

    if (f->returnType == "auto")
    {
        // No return statement found — default to void
        f->returnType = "void";
        if (auto* m = findMethod(f->cls, f->name)) m->returnType = "void";
    }
    else if (!f->cls.empty() && f->returnType != "void")
    {
        // Sync inferred return type back to registry (handles duplicate parsing)
        if (auto* m = findMethod(f->cls, f->name)) m->returnType = f->returnType;
    }

    exitScope();

    // Remove generic type param aliases we pushed
    for (const auto& tp : pushedParams)
        typeAliases.erase(tp);

    currentClass = prevClass;
    currentFunctionNode = prevFunc;
    currentScope = prevScope;
    fnScopeBase = prevFnScopeBase;
}

// Is this expression a String without type-checking it again (that would
// repeat its errors and usage records)? A string literal, an interpolated
// string (`"…".format(…)`), or a variable of type String. Used to mark
// `s = s + e` for the in-place append.
bool Sema::isEvidentlyString(Node* e) {
    if (auto* lit = dynamic_cast<LiteralNode*>(e)) {
        if (!lit->value.empty() && lit->value[0] == '"') return true;
        for (int i = (int)scopeStack.size() - 1; i >= 0; i--) {
            auto it = scopeStack[i].find(lit->value);
            if (it != scopeStack[i].end()) return it->second.type == "String";
        }
        return false;
    }
    if (auto* call = dynamic_cast<CallNode*>(e))
        if (auto* mem = dynamic_cast<MemberAccessNode*>(call->callee.get()); mem && mem->memberName == "format")
            if (auto* lit = dynamic_cast<LiteralNode*>(mem->object.get()); lit && !lit->value.empty() && lit->value[0] == '"')
                return true;
    return false;
}

void Sema::checkVarDecl(VarDeclNode *node)
{
    lastNode = node;

    // Const mutation check: direct rebind AND index/member mutation on a const binding.
    if (node->op != ":=") {
        // Extract the root variable name from whatever LHS shape we have:
        //   m = ...          → LiteralNode("m")
        //   m["k"] = ...     → BinaryOpNode("[]", LiteralNode("m"), ...)
        //   m.field = ...    → MemberAccessNode(LiteralNode("m"), ...)
        std::string rootVar;
        if (auto lit = dynamic_cast<LiteralNode *>(node->lhs.get())) {
            rootVar = lit->value;
        } else if (auto bin = dynamic_cast<BinaryOpNode *>(node->lhs.get())) {
            if (bin->op == "[]")
                if (auto lit = dynamic_cast<LiteralNode *>(bin->left.get()))
                    rootVar = lit->value;
        } else if (auto mem = dynamic_cast<MemberAccessNode *>(node->lhs.get())) {
            if (auto lit = dynamic_cast<LiteralNode *>(mem->object.get()))
                rootVar = lit->value;
        }
        if (!rootVar.empty()) {
            for (int i = (int)scopeStack.size() - 1; i >= 0; i--) {
                if (scopeStack[i].count(rootVar)) {
                    if (scopeStack[i][rootVar].isConst)
                        fatalError("cannot mutate const variable '" + rootVar + "'",
                                   node->line, node->col, node->filePath);
                    break;
                }
            }
        }
    }

    std::string exprType = checkExpression(node->expression.get());

    // A node is a declaration if it uses ':=' OR if it has a type annotation (e.g. `x: Type = val`)
    bool isDecl = (node->op == ":=") || !node->typeAnnotation.empty();

    if (auto tup = dynamic_cast<TupleLiteralNode *>(node->lhs.get()))
    {
        // Tuple destructuring: (a, b) := tuple_expr
        for (auto& elem : tup->elements) {
            if (auto* nameNode = dynamic_cast<LiteralNode*>(elem.get()))
                defineVariable(nameNode->value, "Any");
        }
    }
    else if (auto lit = dynamic_cast<LiteralNode *>(node->lhs.get()))
    {
        // Check if variable already exists in any scope
        bool alreadyDefined = false;
        for (int i = (int)scopeStack.size() - 1; i >= 0; i--) {
            if (scopeStack[i].count(lit->value)) { alreadyDefined = true; break; }
        }

        // `n := 5` where this function already has `n: String`: a function
        // keeps one slot per name, so the second binding would reuse the
        // String one (an internal compiler error on the next use). Say so.
        if (node->op == ":=" && node->typeAnnotation.empty() && alreadyDefined) {
            for (int i = (int)scopeStack.size() - 1; i >= 1; i--) {
                auto it = scopeStack[i].find(lit->value);
                if (it == scopeStack[i].end()) continue;
                const std::string& old = it->second.type;
                bool known = !old.empty() && old != "Any" && old != "auto" && !exprType.empty() &&
                             exprType != "Any" && exprType != "auto" && exprType != "Null";
                if (known && !isCompatibleTypes(old, exprType))
                    reportError("'" + lit->value + "' is already a '" + old + "' in this function; " +
                                "`:=` can't make it a '" + exprType + "' (use another name)",
                                node->line, node->col, node->filePath);
                break;
            }
        }
        if (isDecl || !alreadyDefined) {
            std::string finalType =
                node->typeAnnotation.empty() ? exprType : node->typeAnnotation;
            if (!node->writtenAnnotation.empty() && node->typeAnnotation == "List" &&
                !listElemStruct(node->writtenAnnotation).empty())
                finalType = node->writtenAnnotation;
            // Type-alias substitution (v3.12.0). `type Headers = Map`
            // means `h: Headers := Map()` should land `h` in scope
            // as the underlying type AND have the AST annotation
            // rewritten so Codegen — which reads
            // `vdecl->typeAnnotation` verbatim for its LLVM type
            // lookup and Any-unboxing decisions — sees the
            // canonical type too. Without the AST rewrite,
            // Codegen would query `getLLVMType("Headers")` and
            // fall back to an opaque shape, producing garbage
            // method dispatch downstream (`h.length()` returning
            // 8 instead of 0 on an empty Map).
            //
            // Only rewrite when the alias target is a real type,
            // not a `T → Any` generic-param erasure marker (those
            // are intentionally opaque).
            {
                std::string base = baseType(finalType);
                auto aIt = typeAliases.find(base);
                if (aIt != typeAliases.end() && aIt->second != "Any") {
                    finalType = aIt->second;
                    if (!node->typeAnnotation.empty())
                        node->typeAnnotation = finalType;
                }
            }
            // Stash the inferred type on the node so post-Sema walkers
            // (notably `--symbols-json`) can publish it as an inlay
            // hint at the binding site. Only meaningful when the user
            // didn't explicitly annotate.
            if (node->typeAnnotation.empty()) node->inferredType = exprType;
            else checkAssignType(finalType, exprType, "'" + lit->value + "'", node);
            defineVariable(lit->value, finalType, node->isConst);
        } else {
            // Reassignment — mark the existing binding as used
            std::string varType = resolveVariable(lit->value, lit);
            if (node->op == "=") checkAssignType(varType, exprType, "'" + lit->value + "'", node);
            // String append (`s = s + e` / `s += e`): Codegen's in-place path.
            if (varType == "String") {
                if (node->op == "+=" && exprType == "String") node->stringAppend = true;
                else if (node->op == "=")
                    if (auto* bin = dynamic_cast<BinaryOpNode*>(node->expression.get()); bin && bin->op == "+")
                        if (auto* l = dynamic_cast<LiteralNode*>(bin->left.get()); l && l->value == lit->value)
                            if (isEvidentlyString(bin->right.get())) node->stringAppend = true;
            }
        }
    }
    else if (auto member = dynamic_cast<MemberAccessNode *>(node->lhs.get()))
    {
        std::string objType = checkExpression(member->object.get());
        // `x.field = v` on an untyped value: Codegen stores it after
        // checking the value's runtime type (see dynamicFieldType).
        {
            std::string base = objType;
            if (!base.empty() && base.back() == '?') base.pop_back();
            if (baseType(base) == "Any" && resolveMember("Any", member->memberName) == "unknown") {
                std::string ft = dynamicFieldType(member->memberName);
                if (!ft.empty()) {
                    member->dynFieldType = ft;
                    if (node->op == "=" && ft != "Any")
                        checkAssignType(ft, exprType, "field '" + member->memberName + "'", node);
                    return;
                }
            }
        }
        if (resolveMember(objType, member->memberName) == "unknown") {
            std::string msg = "member '" + member->memberName + "' not found in '" + objType + "'";
            msg += formatHint(suggestMembers(baseType(objType), member->memberName));
            fatalError(msg, member->line, member->col, member->filePath);
        }
        {
            std::string owner = memberOwner(objType, member->memberName);
            if (!owner.empty()) recordUsage(member->memberName, member, "member", owner);   // (`self.x = ...`: a use of x)
        }
        if (node->op == "=")
            checkAssignType(resolveMember(objType, member->memberName), exprType,
                            "field '" + member->memberName + "'", node);
    }
    else if (auto bin = dynamic_cast<BinaryOpNode *>(node->lhs.get()); bin && bin->op == "[]")
    {
        // `obj.field[k] = v` / `xs[i] = v`: check the indexed expression —
        // a field read through an untyped value (`req.locals[k] = v` in a
        // lambda) needs its dynFieldType, or Codegen got no object and the
        // compiler crashed.
        checkExpression(bin->left.get());
        checkExpression(bin->right.get());
    }
}

// `x: T = v`, `x = v` and `obj.field = v` must store a value of the
// slot's type. Unchecked, a String stored into an Int slot either
// became malformed IR (fields) or a pointer read back as a number
// (locals). Unknown / inferred-later types on either side defer, and
// generic args are compared loosely (`List[Int]` slot ← `List` literal).
void Sema::checkAssignType(const std::string &target, const std::string &value,
                           const std::string &what, VarDeclNode *node)
{
    auto unknown = [](const std::string &t) {
        return t.empty() || t == "unknown" || t == "auto" || t == "void";
    };
    if (unknown(target) || unknown(value)) return;
    if (isCompatibleTypes(target, value)) return;
    if (isCompatibleTypes(baseType(target), baseType(value))) return;
    // A specialised generic (`Maybe__Int` from `Maybe[Int]`) accepts what
    // its generic accepts: a variant like `Just` records the generic
    // union `Maybe` as its parent, not each specialisation. Generic
    // unions aren't in monoOrigin, so fall back to the `<generic>__<args>`
    // mangling.
    {
        std::string generic;
        if (auto o = monoOrigin.find(target); o != monoOrigin.end()) generic = o->second.first;
        else if (auto us = target.find("__"); us != std::string::npos && us > 0) generic = target.substr(0, us);
        if (!generic.empty() && generic != value && isCompatibleTypes(generic, baseType(value))) return;
    }
    std::string msg = "cannot assign '" + value + "' to " + what + " of type '" + target + "'";
    if (canonIntType(target) == "Int" && value == "Double")
        msg += " (convert explicitly: `.to_int()` or `as Int`)";
    reportError(msg, node->line, node->col, node->filePath);
}

template <class F> bool Sema::recoverable(F&& fn) {
    const size_t depth = scopeStack.size();
    const std::string cls = currentClass;
    FunctionNode* fnNode = currentFunctionNode;
    const std::string file = currentFilePath;
    recoveryDepth++;
    try {
        fn();
        recoveryDepth--;
        return true;
    } catch (const SemaAbort&) {
        recoveryDepth--;
        while (scopeStack.size() > depth) scopeStack.pop_back();
        currentClass = cls;
        currentFunctionNode = fnNode;
        currentFilePath = file;
        return false;
    }
}

void Sema::checkStatement(Node *node)
{
    if (!currentFunctionNode && !node->moduleName.empty()) topLevelModule = node->moduleName;
    if (recoverable([&] { checkStatementImpl(node); })) return;
    // A declaration that failed still declares its name, so the rest of
    // the body doesn't report "undefined variable" for every later use.
    if (auto* vd = dynamic_cast<VarDeclNode*>(node)) {
        auto* lit = dynamic_cast<LiteralNode*>(vd->lhs.get());
        bool isDecl = vd->op == ":=" || !vd->typeAnnotation.empty();
        if (lit && isDecl && !scopeStack.empty() && !scopeStack.back().count(lit->value))
            defineVariable(lit->value, vd->typeAnnotation.empty() ? "Any" : vd->typeAnnotation);
    }
}

void Sema::checkStatementImpl(Node *node)
{
    if (auto v = dynamic_cast<VarDeclNode *>(node))
        checkVarDecl(v);
    else if (auto u = dynamic_cast<UseNode *>(node))
        checkUse(u);
    else if (auto i = dynamic_cast<IfNode *>(node))
        checkIf(i);
    else if (auto wi = dynamic_cast<WithNode *>(node))
        checkWith(wi);
    else if (auto w = dynamic_cast<WhileNode *>(node))
        checkWhile(w);
    else if (auto f = dynamic_cast<ForNode *>(node))
        checkFor(f);
    else if (auto c = dynamic_cast<CallNode *>(node))
        checkExpression(c);
    else if (auto t = dynamic_cast<TryCatchNode*>(node)) {
        enterScope();
        for (auto& s : t->tryBlock) checkStatement(s.get());
        exitScope();

        for (size_t i = 0; i < t->catchBlocks.size(); ++i) {
            auto& cb = t->catchBlocks[i];
            enterScope();
            for (const std::string& typeName : cb.types) {
                if (!structRegistry.count(typeName)) {
                    std::string msg = "catch type '" + typeName + "' is not defined";
                    msg += formatHint(suggestNames(typeName));
                    fatalError(msg, t->line, t->col, t->filePath);
                }
                if (structRegistry.count("Exception") && !inheritsFromException(typeName))
                    fatalError("catch type '" + typeName + "' does not inherit from 'Exception'",
                               t->line, t->col, t->filePath);
                for (size_t j = 0; j < i; ++j) {
                    for (const std::string& prevType : t->catchBlocks[j].types) {
                        if (inheritsFromException(typeName, prevType)) {
                            std::cerr << "\033[1;33m[WARNING]\033[0m catch (" << cb.varName
                                      << ": " << typeName << ") is unreachable — '"
                                      << prevType << "' in block " << (j + 1)
                                      << " already handles it\n";
                        }
                    }
                }
            }
            if (!cb.varName.empty()) defineVariable(cb.varName, cb.types[0]);
            for (auto& s : cb.body) checkStatement(s.get());
            exitScope();
        }

        for (auto& s : t->finallyBlock) checkStatement(s.get());
    }
    else if (auto ta = dynamic_cast<TypeAliasNode*>(node)) {
        typeAliases[ta->name] = ta->target;
        defineVariable(ta->name, "Type");
    }
    else if (auto m = dynamic_cast<MatchNode*>(node)) {
        std::string scrutType = checkExpression(m->scrutinee.get());
        // Exhaustiveness: if the scrutinee is a tagged-union root and
        // no wildcard arm is present, warn for any missing variant.
        // Doesn't error — runtime fall-through is harmless (the match
        // just exits with no body); the warning surfaces the missed
        // case at compile time without blocking partial matches.
        if (taggedUnionVariants.count(scrutType)) {
            bool hasWildcard = false;
            std::set<std::string> covered;
            for (const auto& arm : m->arms) {
                if (arm.isWildcard) { hasWildcard = true; break; }
                if (arm.isTypeMatch)
                    for (const auto& tn : arm.typeNames) covered.insert(tn);
            }
            if (!hasWildcard) {
                std::vector<std::string> missing;
                for (const auto& v : taggedUnionVariants[scrutType])
                    if (!covered.count(v)) missing.push_back(v);
                if (!missing.empty()) {
                    std::string msg = "non-exhaustive match on '" + scrutType + "' — missing variant";
                    if (missing.size() > 1) msg += "s";
                    msg += ": ";
                    for (size_t i = 0; i < missing.size(); i++) {
                        if (i > 0) msg += ", ";
                        msg += missing[i];
                    }
                    msg += ". Add an arm or a `_` wildcard.";
                    reportWarning(msg, m->line, m->col, m->filePath);
                }
            }
        }
        // v3.8.0: parallel exhaustiveness check for plain enums. A
        // `match c` where `c: Color` and `Color` has variants {Red,
        // Green, Blue} should warn when an arm is missing. Tagged
        // unions already get this; plain enums had no coverage check
        // before, so writing `case Color.Red => …` and forgetting
        // Green silently fell through with no diagnostic.
        //
        // Variant arms are MemberAccess patterns of the form
        // `Color.Red`. Skip arms with guards (they're conditional —
        // the pattern matches but the body may not run) by treating
        // guarded arms as non-covering. Match the tagged-union policy
        // and keep this a warning, not an error: partial matches are
        // legal Quirk, and the fall-through behaviour (match exits
        // silently with no body) doesn't crash anything.
        else if (enumRegistry.count(scrutType)) {
            bool hasWildcard = false;
            std::set<std::string> covered;
            for (const auto& arm : m->arms) {
                if (arm.isWildcard) { hasWildcard = true; break; }
                if (arm.guard) continue;  // conditional — doesn't fully cover
                for (const auto& pat : arm.patterns) {
                    auto* ma = dynamic_cast<MemberAccessNode*>(pat.get());
                    if (!ma) continue;
                    auto* obj = dynamic_cast<LiteralNode*>(ma->object.get());
                    if (!obj || obj->value != scrutType) continue;
                    covered.insert(ma->memberName);
                }
            }
            if (!hasWildcard) {
                std::vector<std::string> missing;
                for (const auto& v : enumRegistry[scrutType]->variants)
                    if (!covered.count(v)) missing.push_back(v);
                if (!missing.empty()) {
                    std::string msg = "non-exhaustive match on enum '" + scrutType + "' — missing variant";
                    if (missing.size() > 1) msg += "s";
                    msg += ": ";
                    for (size_t i = 0; i < missing.size(); i++) {
                        if (i > 0) msg += ", ";
                        msg += scrutType + "." + missing[i];
                    }
                    msg += ". Add an arm or a `_` wildcard.";
                    reportWarning(msg, m->line, m->col, m->filePath);
                }
            }
        }
        for (auto& arm : m->arms) {
            if (arm.isTypeMatch) {
                enterScope();
                if (!arm.bindName.empty()) defineVariable(arm.bindName, arm.typeNames[0], false, true);
                if (arm.guard) checkExpression(arm.guard.get());
                for (auto& s : arm.body) checkStatement(s.get());
                exitScope();
            } else {
                for (auto& pat : arm.patterns) checkExpression(pat.get());
                enterScope();
                // Wildcard-with-bind (`case x`) makes `x` visible in both
                // the guard and the body. Same pattern as `as x` above.
                if (arm.isWildcard && !arm.bindName.empty()) {
                    defineVariable(arm.bindName, "Any", false, true);
                }
                // Tuple destructure (`case (a, b)`): each name is bound to
                // the corresponding tuple slot at codegen time.
                for (auto& n : arm.bindNames) {
                    defineVariable(n, "Any", false, true);
                }
                if (arm.guard) checkExpression(arm.guard.get());
                for (auto& s : arm.body) checkStatement(s.get());
                exitScope();
            }
        }
    }
    else if (auto th = dynamic_cast<ThrowNode*>(node)) {
        if (th->expression) {
            std::string type = checkExpression(th->expression.get());
            if (!structRegistry.count(type))
                fatalError("can only throw struct objects, got '" + type + "'",
                           th->line, 0, th->filePath);
        }
        if (th->cause) checkExpression(th->cause.get());
        // bare throw (nullptr expression): re-raises current exception — no type check needed
    }
    else if (auto r = dynamic_cast<ReturnNode *>(node))
        checkReturn(r);
    else if (auto nl = dynamic_cast<NonlocalNode*>(node)) {
        // Mark nonlocal vars as known so references inside closures type-check cleanly.
        for (const auto& v : nl->vars)
            defineVariable(v, "Any", false, true);
    }
    else if (dynamic_cast<BreakNode*>(node)) { /* no-op */ }
    else if (dynamic_cast<ContinueNode*>(node)) { /* no-op */ }
}

// Walk an if-condition collecting (varName, typeName) pairs from `x is T`
// checks joined by `and`. Pairs are applied as shadowed bindings in the
// then-branch scope so member access / method lookup on `x` inside the
// block resolves against `T`. We skip `or` joins (either side could hold),
// and skip negations.
static void collectNarrowings(Node* cond, std::vector<std::pair<std::string,std::string>>& out) {
    if (!cond) return;
    if (auto* bin = dynamic_cast<BinaryOpNode*>(cond)) {
        if (bin->op == "and") {
            collectNarrowings(bin->left.get(), out);
            collectNarrowings(bin->right.get(), out);
            return;
        }
        if (bin->op == "is") {
            auto* lhs = dynamic_cast<LiteralNode*>(bin->left.get());
            auto* rhs = dynamic_cast<LiteralNode*>(bin->right.get());
            if (lhs && rhs && !lhs->value.empty() && !rhs->value.empty()) {
                char c0 = lhs->value[0];
                // LHS must look like an identifier, not a literal value.
                if (!std::isdigit(static_cast<unsigned char>(c0)) && c0 != '"' && c0 != '\''
                    && lhs->value != "true" && lhs->value != "false" && lhs->value != "null") {
                    out.emplace_back(lhs->value, rhs->value);
                }
            }
        }
    }
}

void Sema::checkIf(IfNode *node)
{
    lastNode = node;
    std::string condType = checkExpression(node->condition.get());
    if (condType != "Bool" && condType != "unknown" && condType != "Any")
        reportError("'if' condition must be 'Bool', got '" + condType + "'",
                    node->line, node->col, node->filePath);
    enterScope();
    {
        std::vector<std::pair<std::string,std::string>> narrowings;
        collectNarrowings(node->condition.get(), narrowings);
        for (auto& [var, type] : narrowings) defineVariable(var, type, false, false);
    }
    for (auto &s : node->thenBranch)
        checkStatement(s.get());
    exitScope();
    for (auto &b : node->elIfBranches)
    {
        std::string elifType = checkExpression(b.condition.get());
        if (elifType != "Bool" && elifType != "unknown")
            reportError("'elif' condition must be 'Bool'", node->line, node->col, node->filePath);
        enterScope();
        {
            std::vector<std::pair<std::string,std::string>> narrowings;
            collectNarrowings(b.condition.get(), narrowings);
            for (auto& [var, type] : narrowings) defineVariable(var, type, false, false);
        }
        for (auto &s : b.body)
            checkStatement(s.get());
        exitScope();
    }
    if (!node->elseBranch.empty())
    {
        enterScope();
        for (auto &s : node->elseBranch)
            checkStatement(s.get());
        exitScope();
    }
}

void Sema::checkWhile(WhileNode *node)
{
    lastNode = node;
    std::string wCondType = checkExpression(node->condition.get());
    if (wCondType != "Bool" && wCondType != "unknown" && wCondType != "Any")
        reportError("'while' condition must be 'Bool'", node->line, node->col, node->filePath);
    enterScope();
    for (auto &s : node->body)
        checkStatement(s.get());
    exitScope();
}

void Sema::checkFor(ForNode *node)
{
    // Sugar: `for v in EnumName` iterates the enum's variants. Treat
    // a bare enum-name literal as if the user had written
    // `EnumName.variants` so checkExpression doesn't trip on the
    // "undefined variable" path. Codegen does the matching rewrite.
    if (auto* lit = dynamic_cast<LiteralNode*>(node->iterable.get())) {
        if (enumRegistry.count(lit->value)) {
            // Variants list yields Any-typed items (boxed ordinals).
            enterScope();
            defineVariable(node->varName, "Any");
            if (!node->varName2.empty()) defineVariable(node->varName2, "Any", false, true);
            for (const auto& dv : node->destructureVars)
                defineVariable(dv, "Any", false, true);
            for (auto& s : node->body) checkStatement(s.get());
            exitScope();
            return;
        }
    }

    std::string iterType = checkExpression(node->iterable.get());
    std::string itemType = "Any";
    std::string elemStruct = listElemStruct(iterType);
    iterType = baseType(iterType);

    if (iterType == "String")
        itemType = "String";    // iterating a String yields length-1 Strings
    else if (iterType == "File")
        itemType = "String";
    else if (structRegistry.count(iterType))
    {
        if (auto* iterFn = findMethod(iterType, iterType + "___iter")) {
            const std::string& iterStruct = iterFn->returnType;
            if (auto* nextFn = findMethod(iterStruct, iterStruct + "___next"))
                itemType = nextFn->returnType;
        }
    }

    // `for i in 0..n`: i is an Int (codegen counts with an i64); it was
    // Any, so `xs[i]` was an error without `for i: Int in`.
    if (dynamic_cast<RangeLiteralNode*>(node->iterable.get()) && node->destructureVars.empty())
        itemType = "Int";

    // `for i, x in xs` over something without a key/value iterator (a
    // List, a String, …) enumerates: `i` is the index, `x` the element.
    // `for k, v in m` over a Map keeps its key/value meaning.
    bool enumerate = !node->varName2.empty() && structRegistry.count(iterType)
                     && !findMethod(iterType, iterType + "___iter_pairs");
    if (!elemStruct.empty() && node->destructureVars.empty()) {
        itemType = elemStruct;
        node->elemType = elemStruct;
    }
    node->itemType  = enumerate ? "Int" : itemType;
    node->itemType2 = enumerate ? itemType : "Any";
    enterScope();
    if (enumerate) {
        defineVariable(node->varName, "Int");
        defineVariable(node->varName2, itemType);
    } else {
        defineVariable(node->varName, itemType);
        if (!node->varName2.empty()) defineVariable(node->varName2, "Any", false, true);
    }
    for (const auto& dv : node->destructureVars)
        defineVariable(dv, "Any", false, true);
    for (auto &s : node->body)
        checkStatement(s.get());
    exitScope();
}

std::string Sema::checkExpression(Node *node)
{
    return canonIntType(checkExpressionImpl(node));
}

std::string Sema::checkExpressionImpl(Node *node)
{
    if (auto lit = dynamic_cast<LiteralNode *>(node))
        return checkLiteral(lit);
    if (auto binOp = dynamic_cast<BinaryOpNode *>(node))
        return checkBinaryOp(binOp);
    if (auto c = dynamic_cast<ConstructorNode *>(node))
        return checkConstructor(c);
    if (auto m = dynamic_cast<MemberAccessNode *>(node))
        return checkMemberAccess(m);
    if (auto c = dynamic_cast<CallNode *>(node)) {
        // `async` / `await` (parser-generated calls, see rewriteAsyncDefine).
        if (auto* callee = dynamic_cast<LiteralNode*>(c->callee.get());
            callee && (callee->value == "__await" || callee->value == "__quirk_spawn") && c->args.size() == 1) {
            std::string argT = checkExpression(c->args[0].value.get());
            if (callee->value == "__quirk_spawn") return "Task";
            // await Task[T] → T; await [tasks] → List; anything else → itself.
            std::string res;
            if (baseType(argT) == "Task") {
                auto targs = extractTypeArgs(argT);
                res = targs.size() == 1 ? targs[0] : "Any";
            } else if (baseType(argT) == "List") {
                res = "List";
            } else {
                res = argT;
            }
            c->awaitType = res;
            return res;
        }
        std::string t = checkCall(c);
        // `async define f() -> T` returns Task[T]: keep T for `await`.
        if (t == "Task") {
            if (auto* callee = dynamic_cast<LiteralNode*>(c->callee.get())) {
                if (FunctionNode* fn = findMethod("", callee->value))
                    if (baseType(fn->writtenReturnType) == "Task")
                        return fn->writtenReturnType;
            } else if (auto* mem = dynamic_cast<MemberAccessNode*>(c->callee.get())) {
                // An async method: obj.m() — find m on obj's type (or a
                // parent). checkCall already typed the object; asking again
                // is only safe (no duplicate errors / usages) for a variable.
                auto* objLit = dynamic_cast<LiteralNode*>(mem->object.get());
                std::string objT;
                if (objLit)
                    for (int i = (int)scopeStack.size() - 1; i >= 0 && objT.empty(); i--) {
                        auto vIt = scopeStack[i].find(objLit->value);
                        if (vIt != scopeStack[i].end()) objT = baseType(vIt->second.type);
                    }
                for (std::string ty = objT; !ty.empty(); ) {
                    if (FunctionNode* fn = findMethod(ty, ty + "_" + mem->memberName)) {
                        if (baseType(fn->writtenReturnType) == "Task") return fn->writtenReturnType;
                        break;
                    }
                    auto sIt = structRegistry.find(ty);
                    ty = (sIt != structRegistry.end() && sIt->second && !sIt->second->parents.empty())
                        ? sIt->second->parents[0] : "";
                }
            }
        }
        // `define f() -> List[P]`: keep the element type for the caller.
        if (t == "List")
            if (auto* callee = dynamic_cast<LiteralNode*>(c->callee.get()))
                if (FunctionNode* fn = findMethod("", callee->value))
                    if (!listElemStruct(fn->writtenReturnType).empty())
                        return fn->writtenReturnType;
        return t;
    }
    if (auto arr = dynamic_cast<ListLiteralNode *>(node))
        return checkListLiteral(arr);
    if (auto map = dynamic_cast<MapLiteralNode *>(node))
        return checkMapLiteral(map);
    if (auto s = dynamic_cast<SetLiteralNode *>(node)) {
        for (auto& e : s->elements) checkExpression(e.get());
        return "Set";
    }
    if (auto comp = dynamic_cast<ListComprehensionNode *>(node)) {
        checkExpression(comp->iterable.get());
        enterScope();
        defineVariable(comp->varName, "Any", false, true);
        if (!comp->varName2.empty()) defineVariable(comp->varName2, "Any", false, true);
        if (comp->condition) checkExpression(comp->condition.get());
        checkExpression(comp->expr.get());
        exitScope();
        return "List";
    }
    if (auto comp = dynamic_cast<MapComprehensionNode *>(node)) {
        checkExpression(comp->iterable.get());
        enterScope();
        defineVariable(comp->varName, "Any", false, true);
        if (!comp->varName2.empty()) defineVariable(comp->varName2, "Any", false, true);
        if (comp->condition) checkExpression(comp->condition.get());
        checkExpression(comp->keyExpr.get());
        checkExpression(comp->valExpr.get());
        exitScope();
        return "Map";
    }
    if (auto tup = dynamic_cast<TupleLiteralNode *>(node)) {
        for (auto& elem : tup->elements) checkExpression(elem.get());
        return "Tuple";
    }
    if (auto lambda = dynamic_cast<LambdaNode *>(node)) {
        FunctionNode* savedFn = currentFunctionNode;
        FunctionNode lambdaStub;
        lambdaStub.name = "<lambda>";
        lambdaStub.returnType = "auto";
        // (its module the enclosing function's: a call in it prefers that
        // module's function, as the function's own calls do)
        if (savedFn) { lambdaStub.moduleName = savedFn->moduleName; lambdaStub.filePath = savedFn->filePath; }
        currentFunctionNode = &lambdaStub;
        enterScope();
        for (const auto& p : lambda->params) {
            std::string t = p.isVariadic ? "List" : (p.type.empty() ? "Any" : p.type);
            defineVariable(p.name, t, false, true);
        }
        if (lambda->isExpression && lambda->exprBody) {
            lambda->inferredReturnType = checkExpression(lambda->exprBody.get());
        } else {
            for (auto& s : lambda->stmtBody) checkStatement(s.get());
            if (!lambdaStub.returnType.empty() && lambdaStub.returnType != "auto" && lambdaStub.returnType != "void")
                lambda->inferredReturnType = lambdaStub.returnType;
        }
        exitScope();
        currentFunctionNode = savedFn;
        return "Callable";
    }
    if (auto tern = dynamic_cast<TernaryNode*>(node)) {
        checkExpression(tern->condition.get());
        std::string thenType = checkExpression(tern->thenExpr.get());
        std::string elseType = checkExpression(tern->elseExpr.get());
        if (thenType == elseType) return thenType;
        // Strip optional markers for comparison
        auto strip = [](const std::string& s) {
            return (!s.empty() && s.back() == '?') ? s.substr(0, s.size() - 1) : s;
        };
        if (strip(thenType) == strip(elseType)) return strip(thenType);
        return thenType;
    }
    if (auto sl = dynamic_cast<SliceNode*>(node)) {
        lastNode = sl;
        std::string objType = checkExpression(sl->object.get());
        if (sl->start) checkExpression(sl->start.get());
        if (sl->end)   checkExpression(sl->end.get());
        if (objType == "String") return "String";
        if (objType == "List")   return "List";
        if (objType == "Bytes")  return "Bytes";
        fatalError("slice '[:]' not supported on type '" + objType + "'",
                   sl->line, sl->col, sl->filePath);
    }
    return "unknown";
}

std::string Sema::checkLiteral(LiteralNode *node)
{
    lastNode = node;
    if (std::isdigit(node->value[0])) {
        if (node->value.find('.') != std::string::npos) return "Double";
        errno = 0;
        (void)std::strtoll(node->value.c_str(), nullptr, 10);
        if (errno == ERANGE)
            reportError("Int literal " + node->value + " is out of range (Int is 64-bit)",
                        node->line, node->col, node->filePath);
        return "Int";
    }
    if (node->value[0] == '"' || node->value[0] == '\'')
        return "String";        // 'x' and "x" both produce length-1 strings
    if (node->value == "true" || node->value == "false")
        return "Bool";
    if (node->value == "null")
        return "Null";
    std::string t = resolveVariable(node->value, node);
    // Bare function name used as a value (passed as an arg, stored
    // in a variable, returned from a function) resolves to its
    // **return type** by default — `apply(dbl, 5)` saw `dbl` typed
    // as `Int` and rejected it against an `Callable` parameter.
    // When the name belongs to a top-level function AND there's no
    // local binding shadowing it, surface it as `Callable` so the
    // call-site type-check passes. The direct-call path at
    // `checkCall(node->callee == LiteralNode)` bypasses checkLiteral
    // entirely and still gets the function's return type.
    if (methodRegistry[""].count(node->value)) {
        // Top-level functions ARE in scopeStack[0] (Pass 1 calls
        // defineVariable with their return type) so a naive "any
        // scope binding == shadowed" check would treat every
        // function name as already-shadowed. Only deeper scopes
        // represent a true local re-binding (`dbl := 42` inside a
        // function body); the global registration is the function
        // itself, not a shadow.
        bool shadowed = false;
        for (int i = (int)scopeStack.size() - 1; i >= 1; --i) {
            if (scopeStack[i].count(node->value)) { shadowed = true; break; }
        }
        if (!shadowed) return "Callable";
    }
    // A struct name used as a value is its constructor (a Callable), unless
    // a variable of that name shadows it.
    auto sIt = structRegistry.find(node->value);
    if (sIt != structRegistry.end() && sIt->second->typeParams.empty()
        && sIt->second->moduleName.rfind("typing", 0) != 0 && sIt->second->moduleName.rfind("core", 0) != 0) {
        bool shadowed = false;
        for (int i = (int)scopeStack.size() - 1; i >= 0; --i)
            if (scopeStack[i].count(node->value)) { shadowed = true; break; }
        if (!shadowed) return "Callable";
    }
    return t;
}

std::string Sema::checkBinaryOp(BinaryOpNode *node)
{
    lastNode = node;
    if (node->op == "not")
    {
        std::string t = checkExpression(node->left.get());
        if (t != "Bool" && t != "Any" && t != "Int")
            fatalError("'not' operand must be 'Bool', got '" + t + "'",
                       node->line, node->col, node->filePath);
        return "Bool";
    }

    // Bitwise not (7.93.0): on Int, or a struct with `__invert__`.
    if (node->op == "~")
    {
        std::string t = checkExpression(node->left.get());
        if (t == "Int" || t == "int" || t.empty() || t == "Any" || t == "auto" ||
            t == "void" || isGenericParam(t))
            return "Int";
        if (structRegistry.count(t)) {
            if (FunctionNode* fn = findMethod(t, t + "___invert"))
                return fn->returnType;
        }
        fatalError("'~' operand must be 'Int', got '" + t + "'",
                   node->line, node->col, node->filePath);
        return "Int";
    }

    if (node->op == "?")
    {
        checkExpression(node->left.get());
        return "Bool";
    }

    if (node->op == "is")
    {
        checkExpression(node->left.get());
        return "Bool";
    }

    if (node->op == "as")
    {
        checkExpression(node->left.get());
        // RHS is always a LiteralNode holding the target type name
        if (auto lit = dynamic_cast<LiteralNode*>(node->right.get()))
            return lit->value;
        return "unknown";
    }

    if (node->op == "in" || node->op == "not in")
    {
        checkExpression(node->left.get());
        checkExpression(node->right.get());
        return "Bool";
    }

    std::string lType = checkExpression(node->left.get());
    std::string rType = checkExpression(node->right.get());

    if (node->op == "and" || node->op == "or")
        return "Bool";

    // Null-coalesce: result is the non-optional type of the LHS
    if (node->op == "??") {
        // Strip trailing ? from lType to get the base type
        std::string base = lType;
        if (!base.empty() && base.back() == '?') base.pop_back();
        return base.empty() ? rType : base;
    }

    // Array Access
    if (node->op == "[]")
    {
        if (std::string es = listElemStruct(lType); !es.empty() && rType == "Int") {
            node->elemType = es;
            return es;
        }
        lType = baseType(lType); // strip generic args: "List[T]" -> "List"
        if (structRegistry.count(lType))
        {
            std::string funcName = lType + "___get";
            if (methodRegistry[lType].count(funcName))
            {
                FunctionNode *func = methodRegistry[lType][funcName];
                if (!func->parameters.empty())
                {
                    std::string expectedKeyType = func->parameters[0].type;
                    bool validKey = (rType == expectedKeyType);
                    if (!validKey)
                        fatalError("type mismatch for '" + lType + "[]': expected '" +
                                   expectedKeyType + "' index, got '" + rType + "'",
                                   node->line, node->col, node->filePath);
                }
                return func->returnType;
            }
        }
        // An untyped value may be a Map (`row["name"]` on a List element or
        // a Map.get result): any key; the runtime checks (quirk_opaque_index).
        if (lType == "Any" || lType == "auto" || lType.empty())
            return "Any";
        if (rType != "Int")
            fatalError("array index must be 'Int', got '" + rType + "'",
                       node->line, node->col, node->filePath);
        if (lType == "Any" || lType == "String")
            return (lType == "String") ? "String" : "Any";
        fatalError("type '" + lType + "' does not support indexing with '[]'",
                   node->line, node->col, node->filePath);
    }

    // Type-compatibility gate for arithmetic / comparison. Reject
    // mismatches *before* the operator-overloading branch — that
    // branch declares a result type (e.g. "Bool" for ==) but
    // doesn't actually verify Codegen will dispatch a struct
    // method, so without this gate `5 == "5"` would land at
    // Codegen's ICmp(i32, String*) and abort the LLVM verifier.
    {
        auto isNumericEarly = [](const std::string& t) {
            return t == "Int" || t == "int" || t == "Double" || t == "double";
        };
        auto isUnknownEarly = [this](const std::string& t) {
            // `void` is the FunctionNode default before Pass-2 infers a
            // return type — treat it the same as Any here so we don't
            // reject correct programs whose callee's return type Sema
            // didn't resolve in time (e.g. resp.status_code coming back
            // as void because the field path lost its annotation).
            // Generic type params (T, K, V, …) in scope are also unknown
            // — `self.value * 2` inside a `Box[T]` method body must
            // compile; codegen falls back to quirk_opaque_to_int for
            // the i8* unbox at runtime.
            if (t.empty() || t == "Any" || t == "Null" || t == "auto" || t == "void") return true;
            return isGenericParam(t);
        };
        bool arith = (node->op == "+" || node->op == "-" || node->op == "*" ||
                      node->op == "/" || node->op == "%");
        bool cmp   = (node->op == "==" || node->op == "!=" || node->op == "<" ||
                      node->op == "<=" || node->op == ">"  || node->op == ">=");
        if (arith || cmp) {
            bool ok = false;
            // Same type is always fine (covers enum==enum, String==String,
            // user-struct==user-struct via overload, etc.).
            if (lType == rType) ok = true;
            // Anything against Any/Null/empty/auto is deferred.
            else if (isUnknownEarly(lType) || isUnknownEarly(rType)) ok = true;
            // `==` / `!=` between a struct and one it inherits from (or that
            // inherits from it): `widget == dropdown` asks whether they're
            // the same object.
            else if ((node->op == "==" || node->op == "!=") &&
                     structRegistry.count(lType) && structRegistry.count(rType) &&
                     (inheritsFromException(lType, rType) || inheritsFromException(rType, lType))) ok = true;
            // Numeric coercion across Int/Double.
            else if (isNumericEarly(lType) && isNumericEarly(rType)) ok = true;
            // `+` with String operand is concat — handled below.
            else if (node->op == "+" && (lType == "String" || rType == "String")) ok = true;
            // `*` with String + Int is repetition (v3.17.0):
            // `"-" * 40` and `3 * "ab"`. Routes to String.__mul.
            else if (node->op == "*" &&
                     ((lType == "String" && rType == "Int") ||
                      (lType == "Int"    && rType == "String"))) ok = true;
            // `*` with List + Int is list repetition (v3.18.0):
            // `[0] * 5` for zero-init, `[1, 2] * 3` for tiling.
            // Routes to List.__mul.
            else if (node->op == "*" &&
                     ((lType == "List" && rType == "Int") ||
                      (lType == "Int"  && rType == "List"))) ok = true;
            // Struct on the LHS with a user-defined __op overload —
            // trust the overload. Built-in primitives (Int / Double /
            // Bool / Char / String) are registered as structs and have
            // findable __eq/__add methods, but Codegen handles them as
            // primitives at the IR level (raw ICmp / CreateAdd) and
            // doesn't actually dispatch to those methods. Exclude
            // them so a primitive-mismatch (Int == String) doesn't
            // silently slip through.
            else if (structRegistry.count(lType)) {
                static const std::set<std::string> primitivesAsStructs = {
                    "Int","Double","Bool","Char","String",
                    "int","double","bool","char","string"
                };
                if (!primitivesAsStructs.count(lType)) {
                    static const std::map<std::string, std::string> magicMap = {
                        {"+","__add"},{"-","__sub"},{"*","__mul"},{"/","__div"},{"%","__mod"},
                        {"==","__eq"},{"!=","__ne"},{"<","__lt"},{"<=","__le"},
                        {">","__gt"},{">=","__ge"},
                    };
                    auto m = magicMap.find(node->op);
                    if (m != magicMap.end()) {
                        FunctionNode* fn = findMethod(lType, lType + "_" + m->second);
                        if (!fn && node->op == "!=")
                            fn = findMethod(lType, lType + "___eq");
                        if (fn) ok = true;
                    }
                }
            }
            if (!ok) {
                fatalError("operator '" + node->op + "' incompatible types: '" +
                           lType + "' and '" + rType + "'",
                           node->line, node->col, node->filePath);
            }
        }
    }

    // Operator Overloading
    if (structRegistry.count(lType))
    {
        std::string magic;
        if (node->op == "+")       magic = "__add";
        else if (node->op == "-")  magic = "__sub";
        else if (node->op == "*")  magic = "__mul";
        else if (node->op == "/")  magic = "__div";
        else if (node->op == "%")  magic = "__mod";
        else if (node->op == "==") magic = "__eq";
        else if (node->op == "!=") magic = "__ne";
        else if (node->op == "<")  magic = "__lt";
        else if (node->op == "<=") magic = "__le";
        else if (node->op == ">")  magic = "__gt";
        else if (node->op == ">=") magic = "__ge";
        else if (node->op == "&")  magic = "__and";
        else if (node->op == "|")  magic = "__or";
        else if (node->op == "^")  magic = "__xor";
        else if (node->op == "<<") magic = "__lshift";
        else if (node->op == ">>") magic = "__rshift";

        if (!magic.empty())
        {
            FunctionNode* fn = findMethod(lType, lType + "_" + magic);
            // For !=, fall back to __eq if __ne is not defined
            if (!fn && node->op == "!=") fn = findMethod(lType, lType + "___eq");
            if (fn) {
                // The right operand must fit the overload's parameter:
                // `"a" * "b"` found String.__mul(n: Int) and was accepted,
                // then Codegen emitted an integer `mul` on two pointers
                // (ICE). Untyped right operands defer to runtime as before.
                bool fits = true;
                if (!fn->parameters.empty()) {
                    const std::string& want = fn->parameters[0].type;
                    bool deferred = rType.empty() || rType == "Any" || rType == "auto" ||
                                    rType == "void" || isGenericParam(rType);
                    fits = want.empty() || want == "Any" || deferred || isCompatibleTypes(want, rType);
                    // User-defined overloads: a mismatch is an error here.
                    if (!fits && !fn->isExtern)
                        fatalError("operator '" + node->op + "' incompatible types: '" + lType +
                                   "' and '" + rType + "' (" + lType + "." + magic +
                                   " expects '" + want + "' on the right)",
                                   node->line, node->col, node->filePath);
                }
                // Builtins (runtime-backed, extern dunders) have their own
                // operand rules below — `"n=" + 5` concatenates although
                // String.__add declares `other: String` — so a mismatch
                // falls through to them instead of being accepted here.
                if (fits) {
                    static const std::set<std::string> boolOps = {"==","!=","<","<=",">",">="};
                    if (boolOps.count(node->op)) return "Bool";
                    return fn->returnType;
                }
            }
        }
    }

    // Primitives
    // Type-compatibility helpers for arithmetic / comparison. Both
    // operands need to be in the same "kind" — Codegen otherwise emits
    // an ICmp against incompatible LLVM types and LLVM's verifier
    // aborts the whole process (no traceback, no chance to catch).
    auto isNumeric = [](const std::string& t) {
        return t == "Int" || t == "int" || t == "Double" || t == "double";
    };
    auto isUnknown = [this](const std::string& t) {
        // Empty / "Any" / "Null" / "auto" / "void" all defer to runtime.
        // `void` shows up when Sema can't resolve a member-access result
        // type (e.g. resp.status_code through a Map.get chain) — treating
        // it as an error here misclassifies correct code. Generic type
        // params (T, K, V, …) currently in scope are also unknown for
        // operator-typing purposes — `self.value * 2` inside a `Box[T]`
        // method body must compile, and at the use site Sema's type-
        // substitution narrows the result correctly. Codegen falls back
        // to `quirk_opaque_to_int` for the i8* unbox at runtime.
        if (t.empty() || t == "Any" || t == "Null" || t == "auto" || t == "void") return true;
        return isGenericParam(t);
    };
    auto compatibleOperands = [&](const std::string& a, const std::string& b) {
        if (a == b) return true;
        if (isUnknown(a) || isUnknown(b)) return true;
        if (isNumeric(a) && isNumeric(b)) return true;
        // Enum vs same-enum already handled by a==b above; enum vs Int
        // is intentionally rejected (use `.value` if you want the int).
        return false;
    };

    // Bitwise (7.93.0): Int with Int; `&` `|` `^` also Bool with Bool
    // (no short-circuit, both sides evaluated). A struct operand uses its
    // `__and__` / `__or__` / … overload above.
    if (node->op == "&" || node->op == "|" || node->op == "^" ||
        node->op == "<<" || node->op == ">>")
    {
        auto isInt = [](const std::string& t) { return t == "Int" || t == "int"; };
        auto isBool = [](const std::string& t) { return t == "Bool" || t == "bool"; };
        bool shift = node->op == "<<" || node->op == ">>";
        if (!shift && isBool(lType) && isBool(rType)) return "Bool";
        if ((isInt(lType) || isUnknown(lType)) && (isInt(rType) || isUnknown(rType))) {
            return "Int";
        }
        if (!shift && ((isBool(lType) && isUnknown(rType)) || (isUnknown(lType) && isBool(rType))))
            return "Bool";
        fatalError("operator '" + node->op + "' incompatible types: '" + lType + "' and '" +
                   rType + "' (bitwise operators take Int" + (shift ? "" : ", or Bool with Bool") + ")",
                   node->line, node->col, node->filePath);
        return "Int";
    }

    if (node->op == "+")
    {
        // `+` is also string concat. Anything + String / String + anything
        // is allowed; numeric + numeric is allowed; otherwise error.
        if (lType == "String" || rType == "String")
            return "String";
        // List concatenation (v3.15.0): `xs + ys` dispatches to
        // `List.__add` and produces a fresh List with `self` ahead of
        // `other`. Pre-v3.15.0 Sema fell through to the numeric
        // compatible-operands branch and typed the expression as Int,
        // which both surfaced wrong types downstream and caused
        // Codegen to emit raw integer add — at runtime it SIGSEGV'd
        // dereferencing the List pointers as integers.
        if (lType == "List" && rType == "List")
            return "List";
        // Map merge (v3.16.0): same pattern as list concat above.
        // Routes to `Map.__add`. Right side wins on key collision.
        if (lType == "Map" && rType == "Map")
            return "Map";
        // Set union (v3.19.0): `s1 + s2` returns a fresh Set
        // containing every element of either. Set difference
        // `s1 - s2` is handled in the arithmetic branch below.
        // Both route through the Quirk-side __add / __sub
        // operator-overload methods that wrap union/difference.
        if (lType == "Set" && rType == "Set")
            return "Set";
        // Both untyped: the runtime decides (String concat / Double / Int),
        // so the result is untyped too — not Int.
        if (lType == "Any" && rType == "Any")
            return "Any";
        if (compatibleOperands(lType, rType)) {
            if (lType == "Double" || rType == "Double")
                return "Double";
            return "Int";
        }
        fatalError("'+' operands must be numeric or include a String; got '" +
                   lType + "' and '" + rType + "'",
                   node->line, node->col, node->filePath);
    }
    if (node->op == "-" || node->op == "*" || node->op == "/" || node->op == "%")
    {
        // String repetition (v3.17.0): `s * n` and `n * s` both
        // route to `String.__mul(self, n)` and yield a fresh
        // String. Python-style — useful for separators ("-" * 40)
        // and ASCII art. Sema typing has to land here before the
        // numeric-only gate below; otherwise the gate rejects
        // String * Int as a type mismatch.
        if (node->op == "*" &&
            ((lType == "String" && rType == "Int") ||
             (lType == "Int"    && rType == "String"))) {
            return "String";
        }
        // List repetition (v3.18.0): same pattern as String above.
        // Routes to `List.__mul(self, n)`.
        if (node->op == "*" &&
            ((lType == "List" && rType == "Int") ||
             (lType == "Int"  && rType == "List"))) {
            return "List";
        }
        // Set difference (v3.19.0): `s1 - s2` routes to
        // `Set.__sub` which wraps the existing Set.difference
        // method. Sema needs the explicit rule because the
        // arithmetic gate below rejects non-numeric operands.
        if (node->op == "-" && lType == "Set" && rType == "Set") {
            return "Set";
        }
        // Arithmetic — both sides must be numeric (or unknown / deferred).
        // Enums are intentionally rejected: `Color.Red + 1` was silently
        // accepted before and produced a wrong-typed Bool/Int at codegen.
        //
        // The `a == b` shortcut in compatibleOperands accepts equal
        // types (`String == String`, `Bool == Bool`) — fine for `==`
        // but wrong for `*` / `-` / `/` / `%`, where only numerics
        // (and unknown/generic placeholders) make sense. Without this
        // explicit numeric check, `"x" * "y"` falls through to Codegen
        // and emits `mul %String* %a, %b` → IR verifier rejection.
        bool eachOk = (isNumeric(lType) || isUnknown(lType)) &&
                      (isNumeric(rType) || isUnknown(rType));
        if (eachOk && !enumRegistry.count(lType) && !enumRegistry.count(rType)) {
            if (lType == "Any" && rType == "Any")
                return "Any";      // decided at runtime (quirk_opaque_binop)
            if (lType == "Double" || rType == "Double")
                return "Double";
            return "Int";
        }
        fatalError("'" + node->op + "' operands must be numeric; got '" +
                   lType + "' and '" + rType + "'",
                   node->line, node->col, node->filePath);
    }
    // Allow comparison between same enum types
    if (node->op == "==" || node->op == "!=") {
        if (enumRegistry.count(lType) && lType == rType) return "Bool";
        // `enum vs same-typed Any / Null` is fine — covers `g != null`,
        // `g == returned_any`. But enum vs unrelated type is rejected.
        if (enumRegistry.count(lType) || enumRegistry.count(rType)) {
            const std::string& other = enumRegistry.count(lType) ? rType : lType;
            if (isUnknown(other)) return "Bool";
            fatalError("cannot compare enum '" +
                       (enumRegistry.count(lType) ? lType : rType) +
                       "' with '" + other + "'",
                       node->line, node->col, node->filePath);
        }
    }

    if (node->op == ">" || node->op == "<" || node->op == ">=" ||
        node->op == "<=" || node->op == "==" || node->op == "!=")
    {
        if (compatibleOperands(lType, rType)) return "Bool";
        // Identity: a struct against its ancestor or descendant (see above).
        if ((node->op == "==" || node->op == "!=") &&
            structRegistry.count(lType) && structRegistry.count(rType) &&
            (inheritsFromException(lType, rType) || inheritsFromException(rType, lType)))
            return "Bool";
        fatalError("cannot compare '" + lType + "' with '" + rType +
                   "' (operator '" + node->op + "')",
                   node->line, node->col, node->filePath);
    }
    fatalError("unsupported operator '" + node->op + "' on types '" + lType + "' and '" + rType + "'",
               node->line, node->col, node->filePath);
}

std::string Sema::checkMemberAccess(MemberAccessNode *node)
{
    lastNode = node;
    // Enum variant access: Direction.North
    if (auto lit = dynamic_cast<LiteralNode*>(node->object.get())) {
        if (enumRegistry.count(lit->value)) {
            EnumNode* en = enumRegistry[lit->value];
            // v2.3.1+: the class-level accessors `.values`, `.names`,
            // `.variants` and the instance accessors `.value`, `.name`,
            // `.ordinal` are now methods (require parens). They're
            // checked via checkCall's member-call branch when invoked
            // as `EnumName.values()` / `g.value()`. Bare property
            // access here is a usage error — point at the new shape.
            static const std::set<std::string> nowMethods = {
                "values", "names", "variants", "value", "name", "ordinal"
            };
            if (nowMethods.count(node->memberName)) {
                fatalError("'" + node->memberName + "' on enum '" + lit->value +
                           "' is a method — write `" + lit->value + "." +
                           node->memberName + "()` (with parens)",
                           node->line, node->col, node->filePath);
            }
            if (node->memberName == "str") return "String";
            auto it = std::find(en->variants.begin(), en->variants.end(), node->memberName);
            if (it == en->variants.end()) {
                std::string msg = "'" + node->memberName + "' is not a variant of enum '" + lit->value + "'";
                msg += formatHint(suggestEnumVariants(lit->value, node->memberName));
                fatalError(msg, node->line, node->col, node->filePath);
            }
            return en->name;
        }
    }

    // v2.3.1+: `.value` / `.ordinal` / `.name` as bare property access
    // on an enum-typed binding is also a usage error (same family).
    // checkCall handles the `g.value()` form below.
    {
        static const std::set<std::string> instanceMethods = {
            "value", "ordinal", "name"
        };
        if (instanceMethods.count(node->memberName)) {
            std::string objType;
            if (auto lit = dynamic_cast<LiteralNode*>(node->object.get())) {
                objType = resolveVariable(lit->value, lit);
            } else {
                objType = checkExpression(node->object.get());
            }
            if (!objType.empty() && objType.back() == '?') objType.pop_back();
            if (enumRegistry.count(objType)) {
                fatalError("'" + node->memberName + "' is a method on enum '" + objType +
                           "' — write `obj." + node->memberName + "()` (with parens)",
                           node->line, node->col, node->filePath);
            }
        }
    }

    // `Int.parse`, `Color.from`: a type name as the receiver is the type,
    // not its constructor (which a bare struct name in a value is).
    std::string objType;
    auto* objLit = dynamic_cast<LiteralNode*>(node->object.get());
    if (objLit && structRegistry.count(objLit->value)) {
        lastNode = objLit;
        objType = resolveVariable(objLit->value, objLit);
    } else {
        objType = checkExpression(node->object.get());
    }
    // Strip Optional marker before method lookup. Preserve the full
    // parameterized form (e.g. `Box[Int]`) in `objTypeFull` so the
    // type-substitution pass below can read out the concrete args;
    // the stripped base name (`Box`) goes through to the actual
    // method/field resolution path.
    if (!objType.empty() && objType.back() == '?') objType.pop_back();
    std::string objTypeFull = objType;
    objType = baseType(objType);

    // Magic attributes
    if (node->memberName == "__name")   return "String";
    if (node->memberName == "__parent") return "String";
    if (node->memberName == "__class")  return "Type";

    if (objType.rfind("MODULE$", 0) == 0)
    {
        std::string modName = objType.substr(7);
        const std::string& funcName = node->memberName;
        if (auto* fn = findMethod("", funcName)) {
            recordUsage(funcName, node, "module", modName, fn->filePath);
            return fn->returnType;
        }
        // `pages.Home` as a value: the struct's constructor.
        if (structRegistry.count(funcName)) {
            recordUsage(funcName, node, "module", modName, structRegistry[funcName]->filePath);
            return "Callable";
        }
        if (moduleConstRegistry.count(funcName)) recordUsage(funcName, node, "module", modName);
        // `syntax.DOC`, `config.greeting`: a module's top-level constant or
        // variable (what `from M use { NAME }` imports) — its type from the
        // global scope, so a local of the same name doesn't get in the way.
        if (moduleConstRegistry.count(funcName) && !scopeStack.empty()) {
            auto& globals = scopeStack.front();
            auto it = globals.find(funcName);
            if (it != globals.end() && !it->second.type.empty()) return it->second.type;
            return "Any";
        }
        {
            std::string msg = "module '" + modName + "' has no function '" + funcName + "'";
            msg += formatHint(suggestModuleFunctions(modName, funcName));
            fatalError(msg, node->line, node->col, node->filePath);
        }
    }

    std::string type = resolveMember(objType, node->memberName);
    if (type != "unknown") {
        std::string owner = memberOwner(objType, node->memberName);
        if (!owner.empty()) recordUsage(node->memberName, node, "member", owner);
    }
    // Substitute generic type params with the concrete args from
    // the receiver type. `b: Box[Int]; b.value` returns the raw
    // field type `T` from resolveMember; we now rewrite it to `Int`
    // so downstream callers (operator typing, function-arg checks,
    // chained .member access) see the narrowed type. This is the
    // v3 phase 3-b Sema substitution — the field still lowers as
    // Any* at codegen time, but Sema-level type information is now
    // properly threaded.
    {
        auto sIt = structRegistry.find(objType);
        if (sIt != structRegistry.end() && !sIt->second->typeParams.empty()) {
            std::vector<std::string> typeArgs = extractTypeArgs(objTypeFull);
            if (!typeArgs.empty()) {
                type = substituteTypeParams(type, sIt->second->typeParams, typeArgs);
            }
        }
    }
    if (type == "unknown") {
        // Numeric tuple-index `.0` / `.1` / … on an Any: at runtime
        // the value is often a Tuple (e.g. `pairs.get(0).0` where
        // `pairs: List<Tuple>`). Codegen has a path that calls the
        // Tuple_get helper on the underlying i8*, so let it through
        // and type the result as Any. Without this, `t: Tuple :=
        // pairs.get(i)` was forced on every tuple-in-collection read.
        if (objType == "Any" && !node->memberName.empty() &&
            std::all_of(node->memberName.begin(), node->memberName.end(),
                        [](char c) { return std::isdigit(static_cast<unsigned char>(c)); })) {
            return "Any";
        }
        // A field of some struct, read from an untyped value (a Callable's
        // result, a Map.get, a plain List's element): Codegen reads it
        // after checking the value's runtime type. Typed as the field's
        // type when every struct with that field agrees.
        if (objType == "Any") {
            std::string ft = dynamicFieldType(node->memberName);
            if (!ft.empty()) {
                node->dynFieldType = ft;
                return node->dynFieldType;
            }
        }
        std::string msg = "'" + objType + "' has no member '" + node->memberName + "'";
        // The usual cause of an unexpected `Any` is a value flowing through
        // a `Callable` (whose return is type-erased) or a Map/List read.
        // The typed-walrus annotation re-narrows the binding and lets the
        // codegen unbox at the assignment — pointing at it turns a
        // head-scratcher into a one-line fix at the callsite.
        if (objType == "Any") {
            msg += "\n  hint: 'Any' values (e.g. Callable returns, Map.get) "
                   "don't carry struct types; annotate the binding to unbox, "
                   "e.g. `resp: T := <expr>`";
        } else {
            // Concrete receiver: surface the closest field/method name
            // so typos like `list.fls` (instead of `filter`) become a
            // one-line fix.
            msg += formatHint(suggestMembers(baseType(objType), node->memberName));
        }
        fatalError(msg, node->line, node->col, node->filePath);
    }
    if (type == "method") {
        if (auto* fn = findMethod(objType, objType + "_" + node->memberName)) {
            const std::string& ret = fn->returnType;
            if (ret.empty() || ret == "auto") return "Any";
            return ret;
        }
        if (structRegistry.count(objType)) {
            for (const auto& par : structRegistry[objType]->parents) {
                std::string pf = par + "_" + node->memberName;
                if (methodRegistry[par].count(pf)) {
                    std::string ret = methodRegistry[par][pf]->returnType;
                    if (ret.empty() || ret == "auto") return "Any";
                    return ret;
                }
            }
        }
        return "Any";
    }
    return type;
}

// Which __init parameter each argument fills: positional ones in order,
// `name=value` ones by name (-1: no such parameter / too many).
static std::vector<int> initArgSlots(FunctionNode* init, const std::vector<std::string>& argNames) {
    std::vector<int> slots(argNames.size(), -1);
    std::vector<bool> used(init->parameters.size(), false);
    for (size_t a = 0; a < argNames.size(); a++) {
        if (argNames[a].empty()) continue;
        for (size_t i = 0; i < init->parameters.size(); i++)
            if (init->parameters[i].name == argNames[a]) { slots[a] = (int)i; used[i] = true; break; }
    }
    size_t next = 0;
    for (size_t a = 0; a < argNames.size(); a++) {
        if (!argNames[a].empty()) continue;
        while (next < used.size() && used[next]) next++;
        if (next < used.size()) { slots[a] = (int)next; used[next] = true; }
    }
    return slots;
}

void Sema::checkInitArgTypes(const std::string& name, FunctionNode* init,
                              const std::vector<std::string>& argTypes,
                              int line, int col, const std::string& filePath,
                              const std::vector<std::string>& argNames) {
    std::vector<int> slots = argNames.empty() ? std::vector<int>() : initArgSlots(init, argNames);
    for (size_t a = 0; a < argTypes.size(); ++a) {
        int i = slots.empty() ? (int)a : slots[a];
        if (i < 0 || i >= (int)init->parameters.size()) continue;
        const auto& param = init->parameters[i];
        if (param.isVariadic) break;
        const std::string& paramType = param.type;
        const std::string& argType   = argTypes[a];
        if (paramType.empty()) continue;       // untyped param — accept anything
        if (argType.empty()) continue;         // unknown arg type — defer
        if (isCompatibleTypes(paramType, argType)) continue;
        std::string which = (!argNames.empty() && !argNames[a].empty())
            ? "argument '" + argNames[a] + "'" : "argument " + std::to_string(a + 1);
        fatalError(which + " of " + name +
                   "() expected '" + paramType + "' but got '" + argType + "'",
                   line, col, filePath);
    }
}

void Sema::checkInitArgCount(const std::string& name, FunctionNode* init,
                              int provided, int line, int col, const std::string& filePath,
                              const std::vector<std::string>& argNames) {
    bool anyNamed = false;
    for (auto& n : argNames) anyNamed = anyNamed || !n.empty();
    if (anyNamed) {
        for (auto& n : argNames) {
            if (n.empty()) continue;
            bool known = false;
            for (auto& p : init->parameters) known = known || p.name == n;
            if (!known) fatalError(name + "() has no parameter '" + n + "'", line, col, filePath);
        }
        std::vector<int> slots = initArgSlots(init, argNames);
        std::vector<bool> filled(init->parameters.size(), false);
        for (int sIdx : slots) {
            if (sIdx < 0) fatalError("too many arguments for " + name + "()", line, col, filePath);
            filled[sIdx] = true;
        }
        for (size_t i = 0; i < init->parameters.size(); i++)
            if (!filled[i] && !init->parameters[i].defaultValue && !init->parameters[i].isVariadic)
                fatalError(name + "() is missing argument '" + init->parameters[i].name + "'", line, col, filePath);
        return;
    }
    int required = 0, total = 0;
    bool hasVariadic = false;
    for (const auto& p : init->parameters) {
        if (p.isVariadic) { hasVariadic = true; break; }
        total++;
        if (!p.defaultValue) required++;
    }
    if (hasVariadic || (provided >= required && provided <= total)) return;

    std::string expect = (required == total)
        ? std::to_string(required) + " argument" + (required == 1 ? "" : "s")
        : "between " + std::to_string(required) + " and " + std::to_string(total) + " arguments";
    fatalError(name + "() takes " + expect +
               " but " + std::to_string(provided) + " " + (provided == 1 ? "was" : "were") + " given",
               line, col, filePath);
}

std::string Sema::checkConstructor(ConstructorNode *node)
{
    lastNode = node;
    if (!structRegistry.count(node->structName)) return "unknown";

    std::string initName = node->structName + "__init";
    if (methodRegistry.count(node->structName) &&
        methodRegistry[node->structName].count(initName)) {
        FunctionNode* init = methodRegistry[node->structName][initName];
        std::vector<std::string> argNames;   // ConstructorNode args are positional
        checkInitArgCount(node->structName, init,
                          (int)node->args.size(), node->line, node->col, node->filePath, argNames);
        std::vector<std::string> argTypes;
        argTypes.reserve(node->args.size());
        for (auto& a : node->args) argTypes.push_back(checkExpression(a.value.get()));
        checkInitArgTypes(node->structName, init, argTypes,
                          node->line, node->col, node->filePath, argNames);
    }

    return node->structName;
}

std::string Sema::checkCall(CallNode *node)
{
    lastNode = node;
    if (auto l = dynamic_cast<LiteralNode *>(node->callee.get())) {
        if (l->value == "super") {
            if (currentClass.empty())
                fatalError("'super' used outside of a struct method", node->line, node->col, node->filePath);
            if (structRegistry[currentClass]->parents.empty())
                fatalError("'" + currentClass + "' has no parent — cannot use 'super'",
                           node->line, node->col, node->filePath);
            return structRegistry[currentClass]->parents[0];
        }

        // Always check all argument expressions so variables inside them
        // are marked used. Collect the resulting types so positional ctor
        // calls below can validate each arg against the matching param.
        std::vector<std::string> argTypes;
        argTypes.reserve(node->args.size());
        for (auto& a : node->args) argTypes.push_back(checkExpression(a.value.get()));

        // Positional constructor call: Foo(...) where Foo is a known struct.
        // Validate argument count against __init (self already stripped by parser).
        if (structRegistry.count(l->value)) {
            recordUsage(l->value, l, "module");                  // (`Point(n)`: a use of Point)
            // Generic struct with inferable type args: `Box(42)` →
            // `Box__Int(42)`. The callee is rewritten in place so Codegen
            // constructs the specialized layout. Uninferable calls keep
            // the uniform (i8*-field) generic.
            if (StructNode* gs = structRegistry[l->value];
                gs && gs->genericTemplate && !gs->typeParams.empty()) {
                bool kw = false;
                for (auto& a : node->args) if (!a.name.empty()) kw = true;
                FunctionNode* ginit = findMethod(l->value, l->value + "__init");
                std::vector<std::string> pTypes, targs;
                if (ginit) for (auto& p : ginit->parameters) pTypes.push_back(p.type);
                if (ginit && !kw && monoInferArgs(gs->typeParams, pTypes, argTypes, targs)) {
                    std::string m = monoInstantiateStruct(l->value, targs);
                    if (!m.empty()) l->value = m;
                }
            }
            std::string initName = l->value + "__init";
            if (methodRegistry.count(l->value) &&
                methodRegistry[l->value].count(initName)) {
                FunctionNode* init = methodRegistry[l->value][initName];
                std::vector<std::string> argNames;
                for (auto& a : node->args) argNames.push_back(a.name);
                checkInitArgCount(l->value, init,
                                  (int)node->args.size(), node->line, node->col, node->filePath, argNames);
                checkInitArgTypes(l->value, init, argTypes,
                                  node->line, node->col, node->filePath, argNames);
            }
            return l->value;
        }

        // Backed-enum value lookup: `Gender("Male")` where Gender is
        // declared `enum Gender(String) { ... }`. Takes exactly one
        // argument of the backing type and returns the enum. Throws
        // ValueError at runtime on no-match — for null-on-miss callers,
        // use `Gender.parse(...)` (routed through the member-access path).
        if (enumRegistry.count(l->value) && !enumRegistry[l->value]->backingType.empty()) {
            EnumNode* en = enumRegistry[l->value];
            if (node->args.size() != 1) {
                fatalError(l->value + "(...) expects exactly one argument of type '" +
                           en->backingType + "' (got " + std::to_string(node->args.size()) + ")",
                           node->line, node->col, node->filePath);
            }
            const std::string& argType = argTypes[0];
            if (!isCompatibleTypes(en->backingType, argType)) {
                fatalError(l->value + "(...) expects '" + en->backingType +
                           "' but got '" + argType + "'",
                           node->line, node->col, node->filePath);
            }
            return l->value;
        }

        {
            std::string vtype = resolveVariable(l->value, l);

            // Hard error: bare call into a module that was imported with `use X`
            // but NOT explicitly named via `from X use { name }`. Forbids:
            //     use slug; slug(base)          // ← error
            // while still allowing the two valid forms:
            //     use slug; slug.slug(base)     // dotted access
            //     from slug use { slug }; slug(base)
            // Another module's alias (a package's own `use .input`): not
            // this module's — the name is the function or builtin it says.
            if (vtype.rfind("MODULE$", 0) == 0) {
                auto own = moduleVisibility.find(contextModuleName());
                if (own == moduleVisibility.end() || own->second.moduleAliases.count(l->value) == 0) {
                    // (a function's binding is its return type: what
                    // resolveVariable gives when no alias hides it)
                    FunctionNode* f = lookupTopLevel(l->value);
                    vtype = f ? (f->returnType.empty() ? "void" : f->returnType) : "Any";
                }
            }
            if (vtype.rfind("MODULE$", 0) == 0) {
                const std::string ctxMod = contextModuleName();
                // Single map lookup instead of count+[] (each was O(log n)).
                bool explicitlyImported = false;
                auto mvIt = moduleVisibility.find(ctxMod);
                if (mvIt != moduleVisibility.end()) {
                    explicitlyImported = mvIt->second.visibleSymbols.count(l->value) > 0;
                }
                if (!explicitlyImported) {
                    std::string mod = vtype.substr(7);
                    std::replace(mod.begin(), mod.end(), '/', '.');
                    fatalError(
                        "cannot call module '" + mod + "' directly. Use '" + mod + "." + l->value
                        + "(...)' or import the function with 'from " + mod + " use { " + l->value + " }'",
                        node->line, node->col, node->filePath);
                }
                // Explicitly imported AND module-aliased — prefer the function.
                FunctionNode* fn = lookupTopLevel(l->value);
                if (fn) {
                    if (!fn->linkageName.empty() && fn->linkageName != l->value)
                        node->resolvedLinkageName = fn->linkageName;
                    return fn->returnType.empty() ? "void" : fn->returnType;
                }
            }

            // Generic function with inferable type args: `identity(42)` →
            // `identity__Int(42)` (see the struct-constructor case above).
            // Runs before the generic-param early return below: a generic
            // fn's scope binding is its declared return type (`Box[T]`),
            // which that check would otherwise read as an unknown → Any.
            if (FunctionNode* gfn = lookupTopLevel(l->value);
                gfn && gfn->genericTemplate && !gfn->typeParams.empty()) {
                bool kw = false;
                for (auto& a : node->args) if (!a.name.empty()) kw = true;
                std::vector<std::string> pTypes, targs;
                for (auto& p : gfn->parameters) pTypes.push_back(p.type);
                if (!kw && monoInferArgs(gfn->typeParams, pTypes, argTypes, targs)) {
                    std::string m = monoInstantiateFunction(gfn, targs);
                    if (!m.empty()) {
                        l->value = m;
                        vtype = resolveVariable(m, l);
                        if (currentFunctionNode)
                            moduleVisibility[currentFunctionNode->moduleName].visibleSymbols.insert(m);
                    }
                }
            }

            // Calling a Callable variable or a generic-param value — return Any
            if (vtype == "Callable" || isGenericParam(vtype)) return "Any";

            // Pass 1 freezes the scope binding to whatever returnType was
            // parsed (or the FunctionNode default "void" when no `-> T`).
            // Pass 2 later infers the real return type from `return`
            // statements and writes it back to the FunctionNode, but the
            // scope binding is never updated. Prefer the live registry
            // entry so callers see e.g. "String" for an inferred-return
            // function whose body returns a String.
            FunctionNode* fn = lookupTopLevel(l->value);
            if (fn) {
                if (!fn->linkageName.empty() && fn->linkageName != l->value)
                    node->resolvedLinkageName = fn->linkageName;
                // Type-check positional arguments against the function's
                // declared parameters. Same shape as the struct-ctor
                // check that landed in 2.2.2 — catches things like
                // `User(name, age, null)` for `age: Int`.
                // If *any* arg has a name, the call uses keyword form
                // (`f(x=1, y=2)`) and positional matching no longer
                // applies — Codegen reorders by name. Skip the
                // positional gate in that case.
                bool anyKwarg = false;
                for (auto& a : node->args) if (!a.name.empty()) { anyKwarg = true; break; }
                // Arity gate: count required (no default) and total
                // params, allow anywhere in between. Skip when the
                // call uses kwargs (Codegen reorders) or when the
                // function is variadic.
                if (!anyKwarg) {
                    int required = 0, total = 0;
                    bool variadic = false;
                    for (const auto& p : fn->parameters) {
                        if (p.isVariadic) { variadic = true; break; }
                        total++;
                        if (!p.defaultValue) required++;
                    }
                    int provided = (int)node->args.size();
                    if (!variadic && (provided < required || provided > total)) {
                        std::string expect = (required == total)
                            ? std::to_string(required) + " argument" + (required == 1 ? "" : "s")
                            : "between " + std::to_string(required) + " and " + std::to_string(total) + " arguments";
                        fatalError(l->value + "() takes " + expect +
                                   " but " + std::to_string(provided) + " " +
                                   (provided == 1 ? "was" : "were") + " given",
                                   node->line, node->col, node->filePath);
                    }
                }
                for (size_t i = 0; !anyKwarg && i < argTypes.size() && i < fn->parameters.size(); ++i) {
                    const auto& param = fn->parameters[i];
                    if (param.isVariadic) break;
                    const std::string& paramType = param.type;
                    const std::string& argType   = argTypes[i];
                    if (paramType.empty() || argType.empty()) continue;
                    if (isCompatibleTypes(paramType, argType)) continue;
                    fatalError("argument " + std::to_string(i + 1) + " of " + l->value +
                               "() expected '" + paramType + "' but got '" + argType + "'",
                               node->line, node->col, node->filePath);
                }
                const std::string& ret = fn->returnType;
                return (ret.empty() || ret == "auto") ? std::string("void") : ret;
            }
            return vtype;
        }
    }

    if (auto m = dynamic_cast<MemberAccessNode *>(node->callee.get()))
    {
        // v2.3.1+: enum class-level accessors as methods.
        // `EnumName.values()` / `.names()` / `.variants()`.
        if (auto* eLit = dynamic_cast<LiteralNode*>(m->object.get())) {
            if (enumRegistry.count(eLit->value) &&
                (m->memberName == "values" ||
                 m->memberName == "names"  ||
                 m->memberName == "variants")) {
                if (!node->args.empty()) {
                    fatalError(eLit->value + "." + m->memberName + "() takes no arguments",
                               node->line, node->col, node->filePath);
                }
                return "List";
            }
        }

        // v2.3.1+: enum instance accessors as methods.
        // `g.value()` / `.ordinal()` / `.name()`. Only fire when
        // memberName is one of the three accessors AND the receiver
        // is plausibly an enum-typed binding. Without these guards
        // we'd call resolveVariable on string/number literals and
        // synthesise spurious "undefined variable" errors for every
        // f-string interpolation (which routes a string literal
        // through this checkCall path).
        if (m->memberName == "value" || m->memberName == "ordinal" || m->memberName == "name") {
            // Skip when the object is the enum class itself —
            // class-level access doesn't go through this branch.
            auto* oLit = dynamic_cast<LiteralNode*>(m->object.get());
            bool isClassLevel = oLit && enumRegistry.count(oLit->value);
            // Skip non-identifier literals (string / numeric / bool / null
            // literals stored as LiteralNode with the raw token text).
            auto isIdentLit = [](const std::string& v) {
                if (v.empty()) return false;
                if (!(std::isalpha((unsigned char)v[0]) || v[0] == '_')) return false;
                for (char c : v) if (!std::isalnum((unsigned char)c) && c != '_') return false;
                return v != "true" && v != "false" && v != "null";
            };
            if (!isClassLevel) {
                std::string objType;
                if (oLit) {
                    if (!isIdentLit(oLit->value)) objType = ""; // not a binding name
                    else objType = resolveVariable(oLit->value, oLit);
                } else {
                    objType = checkExpression(m->object.get());
                }
                if (!objType.empty() && objType.back() == '?') objType.pop_back();
                if (enumRegistry.count(objType)) {
                if (m->memberName == "value") {
                    if (!node->args.empty()) {
                        fatalError("value() takes no arguments",
                                   node->line, node->col, node->filePath);
                    }
                    EnumNode* en = enumRegistry[objType];
                    if (en->backingType.empty()) {
                        fatalError("'" + objType + "' has no backing type — `.value()` is only on backed enums",
                                   node->line, node->col, node->filePath);
                    }
                    return en->backingType;
                }
                if (m->memberName == "ordinal") {
                    if (!node->args.empty()) {
                        fatalError("ordinal() takes no arguments",
                                   node->line, node->col, node->filePath);
                    }
                    return "Int";
                }
                if (m->memberName == "name") {
                    if (!node->args.empty()) {
                        fatalError("name() takes no arguments",
                                   node->line, node->col, node->filePath);
                    }
                    return "String";
                }
                }  // close enumRegistry.count(objType)
            }      // close !isClassLevel
        }          // close memberName-in-set

        // `EnumName.parse(v)` — safe lookup. Returns `EnumName?`:
        // a boxed-Any-int ordinal on hit, null on miss. v2.3.0+
        // lowers nullable enums as i8*, so the proper `EnumName?`
        // return type now flows correctly through `match` and `??`.
        if (auto* eLit = dynamic_cast<LiteralNode*>(m->object.get())) {
            if (m->memberName == "parse" && enumRegistry.count(eLit->value) &&
                !enumRegistry[eLit->value]->backingType.empty()) {
                EnumNode* en = enumRegistry[eLit->value];
                for (auto& a : node->args) checkExpression(a.value.get());
                if (node->args.size() != 1) {
                    fatalError(eLit->value + ".parse(...) expects exactly one argument of type '" +
                               en->backingType + "' (got " + std::to_string(node->args.size()) + ")",
                               node->line, node->col, node->filePath);
                }
                return eLit->value + "?";
            }
        }

        std::string objType;
        {
            // `Int.parse(...)`: a type name receiver is the type itself.
            auto* objLit = dynamic_cast<LiteralNode*>(m->object.get());
            if (objLit && structRegistry.count(objLit->value)) {
                lastNode = objLit;
                objType = resolveVariable(objLit->value, objLit);
            } else {
                objType = checkExpression(m->object.get());
            }
        }
        // `xs.clear().length()`: calling a method on a call that returns
        // nothing reached Codegen and died as malformed IR. Reported only
        // when the inner method is declared `-> void` — Sema also says
        // "void" for types it can't resolve, which must keep deferring.
        if (objType == "void") {
            if (auto* inner = dynamic_cast<CallNode*>(m->object.get()))
                if (auto* im = dynamic_cast<MemberAccessNode*>(inner->callee.get())) {
                    std::string recv = baseType(checkExpression(im->object.get()));
                    std::function<FunctionNode*(const std::string&)> find = [&](const std::string& t) -> FunctionNode* {
                        auto sIt = structRegistry.find(t);
                        if (sIt == structRegistry.end()) return nullptr;
                        if (FunctionNode* f = findMethod(t, t + "_" + im->memberName)) return f;
                        for (const auto& p : sIt->second->parents) if (FunctionNode* f = find(p)) return f;
                        return nullptr;
                    };
                    if (FunctionNode* f = find(recv); f && f->returnType == "void")
                        fatalError("'" + im->memberName + "()' returns nothing, so '." + m->memberName
                                   + "()' can't be called on its result",
                                   node->line, node->col, node->filePath);
                }
        }
        // Strip Optional marker and generic type args before method lookup
        if (!objType.empty() && objType.back() == '?') objType.pop_back();
        objType = baseType(objType);

        // --- THE FIX: Handle Module Constructor Calls (e.g. io.File) ---
        if (objType.rfind("MODULE$", 0) == 0) {
            std::vector<std::string> argTypes;
            argTypes.reserve(node->args.size());
            for (auto& a : node->args) argTypes.push_back(checkExpression(a.value.get()));
            std::string funcName = m->memberName;

            // 1. Is it a Struct Constructor? Check its arguments like a
            //    bare `Theme(...)` (`ui.Theme(...)` missing one wasn't
            //    reported inside a function).
            if (structRegistry.count(funcName)) {
                recordUsage(funcName, m, "module", objType.substr(7), structRegistry[funcName]->filePath);   // (`ui.Button(...)`)
                std::string initName = funcName + "__init";
                if (methodRegistry.count(funcName) && methodRegistry[funcName].count(initName)) {
                    FunctionNode* init = methodRegistry[funcName][initName];
                    std::vector<std::string> argNames;
                    for (auto& a : node->args) argNames.push_back(a.name);
                    checkInitArgCount(funcName, init, (int)node->args.size(),
                                      node->line, node->col, node->filePath, argNames);
                    checkInitArgTypes(funcName, init, argTypes,
                                      node->line, node->col, node->filePath, argNames);
                }
                return funcName;
            }

            // 2. Is it a standard Module Function? `toml.parse` names
            //    its module, so prefer that module's overload over
            //    whatever bare `parse` the caller imported.
            FunctionNode* fn = nullptr;
            {
                std::string mod = objType.substr(7);  // strip MODULE$
                std::replace(mod.begin(), mod.end(), '/', '.');
                auto cit = topLevelOverloads.find(funcName);
                if (cit != topLevelOverloads.end())
                    for (FunctionNode* f : cit->second)
                        if (f->moduleName == mod || f->moduleName.rfind(mod + ".", 0) == 0) { fn = f; break; }
            }
            if (!fn) fn = lookupTopLevel(funcName);
            if (fn && !fn->linkageName.empty() && fn->linkageName != funcName)
                node->resolvedLinkageName = fn->linkageName;
            if (fn) recordUsage(funcName, m, "module", objType.substr(7), fn->filePath);            // (`fs.basename(p)`)
            if (fn) {
                bool anyKwarg = false;
                for (auto& a : node->args) if (!a.name.empty()) { anyKwarg = true; break; }
                if (!anyKwarg) {
                    // Arity gate — same shape as the free-fn check
                    // above. Catches `test.assert_eq(x,)` (1 arg
                    // when 2 required) before Codegen emits a call
                    // with too few operands and trips the verifier.
                    int required = 0, total = 0;
                    bool variadic = false;
                    for (const auto& p : fn->parameters) {
                        if (p.isVariadic) { variadic = true; break; }
                        total++;
                        if (!p.defaultValue) required++;
                    }
                    int provided = (int)node->args.size();
                    if (!variadic && (provided < required || provided > total)) {
                        std::string expect = (required == total)
                            ? std::to_string(required) + " argument" + (required == 1 ? "" : "s")
                            : "between " + std::to_string(required) + " and " + std::to_string(total) + " arguments";
                        fatalError(funcName + "() takes " + expect +
                                   " but " + std::to_string(provided) + " " +
                                   (provided == 1 ? "was" : "were") + " given",
                                   node->line, node->col, node->filePath);
                    }
                    // Type-check each argument against its parameter (by name
                    // for `name=value`).
                    for (size_t i = 0; i < argTypes.size() && i < node->args.size(); ++i) {
                        int pi = paramIndexFor(fn, node->args, i);
                        if (pi < 0 || pi >= (int)fn->parameters.size()) continue;
                        const auto& param = fn->parameters[pi];
                        if (param.isVariadic) break;
                        const std::string& paramType = param.type;
                        const std::string& argType   = argTypes[i];
                        if (paramType.empty() || argType.empty()) continue;
                        if (isCompatibleTypes(paramType, argType)) continue;
                        fatalError("argument " + std::to_string(i + 1) + " of " + funcName +
                                   "() expected '" + paramType + "' but got '" + argType + "'",
                                   node->line, node->col, node->filePath);
                    }
                }
                return fn->returnType;
            }

            // Neither a struct constructor nor a known top-level
            // function in any loaded module. Before v3.10.0 Sema
            // silently returned "void" here and Codegen failed late
            // with `Unknown function 'X'` and no hint. Surfacing the
            // error at Sema time lets us suggest near-by names from
            // the actual module the user wrote (`net.gte` → `get`).
            {
                std::string modName = objType.substr(7);  // strip MODULE$
                std::replace(modName.begin(), modName.end(), '/', '.');
                std::string msg = "module '" + modName + "' has no function '" + funcName + "'";
                msg += formatHint(suggestModuleFunctions(modName, funcName));
                fatalError(msg, node->line, node->col, node->filePath);
            }
            return "void";
        }
        // ---------------------------------------------------------------

        if (objType == "int") objType = "Int";
        else if (objType == "double") objType = "Double";
        else if (objType == "bool") objType = "Bool";
        else if (objType == "cstring" || objType == "string" || objType == "char") objType = "String";

        // Method calls on an `Any` receiver defer to runtime — the
        // static type of the return can't be known, so it's `Any`.
        // Previously Sema fell all the way through to `return "void"`
        // at the bottom, which propagated a void into downstream
        // type-checks and rejected valid code like:
        //
        //     b := blocks.__get(i).trim()   // b was typed 'void'
        //     render_block(b)                // Sema: expected String, got void
        //
        // where `blocks.__get(i)` correctly returned Any but the
        // subsequent `.trim()` chain lost that. Returning "Any" here
        // pushes the type check to runtime — same policy as calling
        // through a Callable variable or accessing an Any field.
        if (objType == "Any" || objType == "auto") {
            for (auto& a : node->args) checkExpression(a.value.get());
            return "Any";
        }

        // Builtin method return types for core primitives.
        // These are defined in Quirk's core library files which may not always
        // be loaded, so we hard-code their return types here as a fallback to
        // prevent false type errors (e.g. String.to_int() resolving as 'void').
        static const std::map<std::string, std::map<std::string, std::string>> builtinMethods = {
            {"String", {
                {"to_int",     "Int"},
                {"to_float",   "Double"},
                {"to_bool",    "Bool"},
                {"lower",      "String"},
                {"upper",      "String"},
                {"is_alpha",   "Bool"},
                {"is_digit",   "Bool"},
                {"is_space",   "Bool"},
                {"is_upper",   "Bool"},
                {"is_lower",   "Bool"},
                {"trim",       "String"},
                {"split",      "List"},
                {"join",       "String"},
                {"find",       "Int"},
                {"contains",   "Bool"},
                {"startswith", "Bool"},
                {"endswith",   "Bool"},
                {"replace",    "String"},
                {"substring",  "String"},
                {"str",        "String"},
                {"format",     "String"},
            }},
            {"Int", {
                {"str",        "String"},
                {"to_float",   "Double"},
                {"parse",      "Int"},
            }},
            {"Double", {
                {"str",       "String"},
                {"__str",     "String"},
                {"__eq",      "Bool"},
                {"__lt",      "Bool"},
                {"to_int",    "Int"},
                {"abs",       "Double"},
                {"ceil",      "Double"},
                {"floor",     "Double"},
                {"round",     "Double"},
                {"sqrt",      "Double"},
                {"parse",     "Double"},
            }},
            {"Bool", {
                {"str",        "String"},
                {"parse",      "Bool"},
            }},
            {"List", {
                {"get",        "Any"},
                {"length",     "Int"},
                {"append",     "void"},
                {"pop",        "Any"},
            }},
            {"Map", {
                {"get",        "Any"},
                {"put",        "void"},
                {"length",     "Int"},
            }},
        };
        // Argument count against a method's declaration, like top-level
        // calls get. Without it, `"ab".ljust(4)` (needs a pad) or
        // `[3, 1].sort()` (needs a comparator) reached Codegen with too
        // few operands and died as "Internal compiler error: malformed IR".
        auto checkMethodArity = [&](FunctionNode* func, const std::string& display) {
            bool anyKwarg = false;
            for (auto& a : node->args) if (!a.name.empty()) { anyKwarg = true; break; }
            if (!func || anyKwarg) return;
            int required = 0, total = 0;
            for (const auto& p : func->parameters) {
                if (p.isVariadic) return;
                if (p.name == "self") continue;
                total++;
                if (!p.defaultValue) required++;
            }
            int provided = (int)node->args.size();
            if (provided >= required && provided <= total) return;
            std::string expect = (required == total)
                ? std::to_string(required) + " argument" + (required == 1 ? "" : "s")
                : "between " + std::to_string(required) + " and " + std::to_string(total) + " arguments";
            fatalError(display + "() takes " + expect + " but " + std::to_string(provided) + " "
                       + (provided == 1 ? "was" : "were") + " given",
                       node->line, node->col, node->filePath);
        };
        auto findInHierarchy = [&](const std::string& type, auto& self) -> FunctionNode* {
            auto sIt = structRegistry.find(type);
            if (sIt == structRegistry.end()) return nullptr;
            if (FunctionNode* f = findMethod(type, type + "_" + m->memberName)) return f;
            for (const std::string& parent : sIt->second->parents)
                if (FunctionNode* f = self(parent, self)) return f;
            return nullptr;
        };

        // Methods on a Task (it's built in, not a struct).
        if (baseType(objType) == "Task") {
            const std::string& mname = m->memberName;
            static const std::map<std::string, std::pair<int, std::string>> taskMethods = {
                {"done", {0, "Bool"}}, {"cancel", {0, "void"}}, {"wait", {1, "Bool"}}};
            auto it = taskMethods.find(mname);
            if (it == taskMethods.end())
                fatalError("Unknown method 'Task." + mname + "'\n  hint: a Task has done(), cancel() and wait(ms); `await` it for its result",
                           m->line, m->col, m->filePath);
            if ((int)node->args.size() != it->second.first)
                fatalError("Task." + mname + "() takes " + std::to_string(it->second.first) + " argument" +
                           (it->second.first == 1 ? "" : "s") + " but " + std::to_string(node->args.size()) +
                           (node->args.size() == 1 ? " was" : " were") + " given", node->line, node->col, node->filePath);
            for (auto& a : node->args) {
                std::string at = checkExpression(a.value.get());
                if (mname == "wait" && !isCompatibleTypes("Int", at))
                    fatalError("argument 1 of Task.wait() expected 'Int' but got '" + at + "'", node->line, node->col, node->filePath);
            }
            node->taskMethod = mname;
            return it->second.second;
        }
        auto bmIt = builtinMethods.find(objType);
        if (bmIt != builtinMethods.end()) {
            auto mIt = bmIt->second.find(m->memberName);
            if (mIt != bmIt->second.end()) {
                checkMethodArity(findInHierarchy(objType, findInHierarchy), objType + "." + m->memberName);
                for (auto& a : node->args) checkExpression(a.value.get());
                return mIt->second;
            }
        }

        if (structRegistry.count(objType))
        {
            auto searchMethod = [&](const std::string& currentType, auto& self) -> std::string {
                auto sIt = structRegistry.find(currentType);
                if (sIt == structRegistry.end()) return "";

                std::string funcName = currentType + "_" + m->memberName;
                // __init is stored as `<Type>__init` (single underscore
                // connector swallowed by the double-underscore method
                // name) while every other dunder lands at
                // `<Type>___<dunder>` (triple). Without this fallback,
                // `super().__init(complex_arg)` skipped the arg-type
                // check entirely — and `"x" * msg` slipped past Sema
                // → Codegen ICE on `mul %String*, %String*`.
                FunctionNode* func = findMethod(currentType, funcName);
                if (!func && m->memberName == "__init") {
                    func = findMethod(currentType, currentType + "__init");
                }
                if (func) {
                    recordUsage(m->memberName, m, "member", currentType);
                    checkMethodArity(func, objType + "." + m->memberName);
                    for (size_t i = 0; i < node->args.size(); ++i) {
                        // A `name=value` argument checks against that parameter
                        // (it was checked by position: `w.text(..., font=f)`
                        // against `scale`).
                        int pi = paramIndexFor(func, node->args, i);
                        if (pi < 0 || pi >= (int)func->parameters.size()) {
                            checkExpression(node->args[i].value.get());
                            continue;
                        }
                        if (func->parameters[pi].isVariadic) break;
                        std::string argType = checkExpression(node->args[i].value.get());
                        const std::string& paramType = func->parameters[pi].type;
                        if (!isCompatibleTypes(paramType, argType))
                            fatalError("argument " + std::to_string(i + 1) + " of '" + funcName +
                                       "' expected '" + paramType + "' but got '" + argType + "'",
                                       node->line, node->col, node->filePath);
                    }
                    const std::string& ret = func->returnType;
                    return (ret.empty() || ret == "auto") ? std::string("Any") : ret;
                }

                for (const std::string& parent : sIt->second->parents) {
                    std::string res = self(parent, self);
                    if (!res.empty()) return res;
                }
                return "";
            };

            std::string retType = searchMethod(objType, searchMethod);
            if (!retType.empty()) return retType;

            // No such method on a concrete struct. Codegen would stop with
            // "Unknown method" at build time; report it here so `--check`
            // (and the editors) see it too. Skipped: fields called like
            // methods, the members Codegen synthesizes for every struct,
            // interfaces and generic parameters (dispatched at runtime).
            static const std::set<std::string> synthesized = {
                "str", "traceback", "__name", "__class", "__parent", "__init"};
            // Codegen also accepts `xs.set(i, v)` for a `__set` dunder.
            auto hasDunder = [&](const std::string& type, auto& self) -> bool {
                auto sIt = structRegistry.find(type);
                if (sIt == structRegistry.end()) return false;
                if (findMethod(type, type + "___" + m->memberName)) return true;
                for (const std::string& parent : sIt->second->parents)
                    if (self(parent, self)) return true;
                return false;
            };
            if (!synthesized.count(m->memberName) && !interfaceRegistry.count(objType) &&
                !isGenericParam(objType) && resolveMember(objType, m->memberName) == "unknown" &&
                !hasDunder(objType, hasDunder)) {
                for (auto& a : node->args) checkExpression(a.value.get());
                // Names from other languages whose Quirk spelling is too far
                // off for the edit-distance suggestions to find.
                static const std::map<std::pair<std::string, std::string>, std::string> equivalents = {
                    {{"Map", "contains"},     "`has`"},
                    {{"Map", "contains_key"}, "`has`"},
                    {{"Map", "set"},          "`put`"},
                    {{"List", "join"},        "`sep.join(list)` (join is a String method)"},
                    {{"List", "push"},        "`append`"},
                    {{"List", "size"},        "`length`"},
                    {{"List", "len"},         "`length`"},
                    {{"String", "len"},       "`length`"},
                    {{"String", "size"},      "`length`"},
                    {{"String", "to_double"}, "`to_float`"},
                    {{"Int", "to_double"},    "`to_float`"},
                    {{"String", "strip"},     "`trim`"},
                };
                std::string hint;
                auto eq = equivalents.find({objType, m->memberName});
                if (eq != equivalents.end()) hint = "\n  hint: did you mean " + eq->second + "?";
                else hint = formatHint(suggestMembers(objType, m->memberName));
                fatalError("Unknown method '" + objType + "." + m->memberName + "'" + hint,
                           m->line, m->col, m->filePath);
            }
            // A field called like a method (`self.on_picture(x)`, a Callable
            // field) or a member Codegen makes: its arguments checked all the
            // same. They weren't — so a module call in one (`self.on_picture(
            // base64.encode(png))`) was never resolved to its module, and
            // Codegen took whichever `encode` it found (encoding.hex's).
            for (auto& a : node->args) checkExpression(a.value.get());
            return "Any";
        }
    }
    // Last resort: the callee is some other expression form, e.g. a chained
    // call like `dec(foo)(arg)` produced by decorator desugaring. Type-check
    // the callee; if it yields a Callable, treat the call's return type as
    // `Any` (same policy as calling a Callable variable above). Restricted
    // to callees we haven't already classified to avoid re-entering the
    // MemberAccess/Literal paths and changing existing error reporting.
    if (!dynamic_cast<LiteralNode*>(node->callee.get())
     && !dynamic_cast<MemberAccessNode*>(node->callee.get())) {
        for (auto& a : node->args) checkExpression(a.value.get());
        std::string calleeTy = checkExpression(node->callee.get());
        // Calling something whose type is `Callable` or `Any` produces an
        // unknown (Any) value. Calling something of any other concrete type
        // is a type error elsewhere; here we just bail out as void.
        if (calleeTy == "Callable" || calleeTy == "Any") return "Any";
    }
    // Fall-through: method not resolved via any lookup path. Before
    // v5.3.5 this returned "void", which then poisoned every
    // downstream assignment / arg-check with the "expected X, got void"
    // class of error — same root cause as the v5.3.2 Any.method() bug.
    //
    // Returning "Any" here defers the shape check to runtime (the
    // Codegen coercion helper in CoerceGen unboxes at the call site).
    // Consistent with the Any-receiver / Callable-invocation policies
    // above. Trades one class of false-positive Sema rejections for
    // Sema being more permissive about method existence; runtime still
    // throws on genuinely-wrong method dispatch.
    return "Any";
}

std::string Sema::checkListLiteral(ListLiteralNode *node)
{
    lastNode = node;
    if (!structRegistry.count("List"))
        fatalError("'List' type not available — is core loaded?", node->line, node->col, node->filePath);
    std::string common;
    bool uniform = !node->elements.empty();
    for (auto &elem : node->elements) {
        std::string t = checkExpression(elem.get());
        if (common.empty()) common = t;
        else if (t != common) uniform = false;
    }
    // `[P(..), P(..)]` is a List[P]: indexing and iterating it yield P.
    if (uniform && !listElemStruct("List[" + common + "]").empty())
        return "List[" + common + "]";
    return "List";
}

std::string Sema::checkMapLiteral(MapLiteralNode *node)
{
    lastNode = node;
    if (!structRegistry.count("Map"))
        fatalError("'Map' type not available — is core loaded?", node->line, node->col, node->filePath);
    for (auto &pair : node->elements)
    {
        std::string keyType = checkExpression(pair.first.get());
        if (keyType != "String")
            fatalError("map keys must be 'String', got '" + keyType + "'",
                       node->line, node->col, node->filePath);
        checkExpression(pair.second.get());
    }
    return "Map";
}


// Primitive/builtin type names that are always "known"
static bool isKnownType(const std::string& t) {
    static const std::set<std::string> known = {
        "Int","Double","Bool","Char","String","Any","void","List","Map","Tuple",
        "Set","Queue","Bytes","File","Callable","Task","auto","unknown",
        "int","double","bool","char","string","cstring",
        "Null","null"
    };
    return known.count(t) > 0;
}

std::string Sema::listElemStruct(const std::string& t) const {
    if (baseType(t) != "List") return "";
    auto args = extractTypeArgs(t);
    if (args.size() != 1) return "";
    const std::string& e = args[0];
    static const std::set<std::string> builtin = {
        "Int","Double","Bool","Char","String","Any","List","Map","Set","Queue",
        "Bytes","Tuple","Callable","Type","File","Null"};
    if (builtin.count(e) || e.find('[') != std::string::npos) return "";
    auto it = structRegistry.find(e);
    if (it == structRegistry.end() || !it->second->typeParams.empty() ||
        !it->second->genericBase.empty()) return "";
    return e;
}

// The parameter argument `i` of a call fills: by name for `name=value`,
// else by position. -1 when the name matches no parameter.
int Sema::paramIndexFor(FunctionNode* fn, const std::vector<Arg>& args, size_t i) {
    const std::string& nm = args[i].name;
    size_t off = (!fn->parameters.empty() && fn->parameters[0].name == "self") ? 1 : 0;
    if (nm.empty()) return (int)(i + off);
    for (size_t k = 0; k < fn->parameters.size(); ++k)
        if (fn->parameters[k].name == nm) return (int)k;
    return -1;
}

bool Sema::isGenericParam(const std::string& t) const {
    if (typeAliases.count(t) && typeAliases.at(t) == "Any") return true;
    return !isKnownType(t) && !structRegistry.count(t) && !enumRegistry.count(t);
}

bool Sema::isCompatibleTypes(const std::string &expected_, const std::string &actual_)
{
    const std::string expected = canonIntType(expected_), actual = canonIntType(actual_);
    if (expected == actual) return true;
    if (isGenericParam(expected) || isGenericParam(actual)) return true;
    if (expected == "Any" || actual == "Any") return true;

    // Null compatibility: `null` (actual="Null") is allowed for any
    // pointer-like target — nullable annotations (`T?`), structs,
    // collection/reference types, enums-nope (no null state), and
    // primitives-nope (no null state either). Without the primitive
    // and enum carve-outs, `User(name, age, null)` for `age: Int`
    // used to flow through Sema and resurface as malformed-IR / a
    // SIGSEGV on the first dereference.
    if (expected == "Null" || actual == "Null") {
        const std::string& other = (expected == "Null") ? actual : expected;
        if (other.empty()) return true;                  // untyped param — defer
        if (!other.empty() && other.back() == '?') return true;
        // Primitive scalars have no null state.
        if (other == "Int" || other == "int" ||
            other == "Double" || other == "double" ||
            other == "Bool" || other == "bool" ||
            other == "Char" || other == "char") return false;
        // Enums lower to i32 ordinals — no representation for null.
        if (enumRegistry.count(other)) return false;
        // Everything else (structs, Any, collections, Callable, …) is
        // reference-shaped and can hold a null pointer at the IR level.
        return true;
    }

    // Enum compatibility: same-enum already matched above. An enum lowers
    // to i32 at codegen time, so it's bidirectionally compatible with
    // Int — useful for e.g. `Direction.North.to_int()` and explicit
    // `Int` ↔ enum casts. But anything else against an enum (String,
    // Bool, a different enum) is a real mismatch — without this, every
    // arg-type check that mentions an enum used to silently pass.
    bool expIsEnum = enumRegistry.count(expected) > 0;
    bool actIsEnum = enumRegistry.count(actual) > 0;
    if (expIsEnum || actIsEnum) {
        const std::string& other = expIsEnum ? actual : expected;
        return other == "Int" || other == "int";
    }

    // Implicit widening coercions
    if (expected == "Double" && actual == "Int") return true;
    if (expected == "double" && actual == "Int") return true;
    if (expected == "Char"   && actual == "Int") return true;

    // Pointer compatibility
    bool expIsPtr = (expected == "Any" || expected == "String");
    bool actIsPtr = (actual   == "Any" || actual   == "String");
    if (expIsPtr && actIsPtr) return true;

    // Struct inheritance: `Ok` (parent `Result`) is compatible with
    // anything declared as `Result`. Walks the parent chain
    // transitively. Drives both struct subtyping in the wild and
    // tagged-union variant→union assignability (v2.4 — each variant
    // is desugared into a child StructNode with `parents = {union}`).
    if (structRegistry.count(actual)) {
        std::function<bool(const std::string&)> walks = [&](const std::string& s) -> bool {
            auto it = structRegistry.find(s);
            if (it == structRegistry.end()) return false;
            for (const auto& p : it->second->parents) {
                if (p == expected) return true;
                if (walks(p)) return true;
            }
            return false;
        };
        if (walks(actual)) return true;
    }

    return false;
}

bool Sema::inheritsFromException(const std::string& typeName, const std::string& baseType)
{
    if (typeName == baseType) return true;
    if (!structRegistry.count(typeName)) return false;
    for (const auto& parent : structRegistry.at(typeName)->parents) {
        if (inheritsFromException(parent, baseType)) return true;
    }
    return false;
}

// Find the right top-level FunctionNode for `name` from the
// perspective of the current call site. When two packages export
// the same name (e.g. `html.input` vs `console.input`), the
// single-slot `methodRegistry[""][name]` is whichever Pass 1 saw
// last — so console's internal `input(prompt_str)` would route
// through html's signature and trip arity. We track collisions in
// `topLevelOverloads` and disambiguate here by preferring a
// candidate visible from the calling function's module, falling
// back to the single-slot entry.
FunctionNode* Sema::lookupTopLevel(const std::string& name) {
    // v3.11.0: dereference import aliases from the caller's module.
    // `from url use { parse as url_parse }` records `url_parse →
    // parse` in the current module's importAliases; resolving
    // `url_parse(args)` substitutes the source name so the rest of
    // the lookup chain (overload disambig + methodRegistry) finds
    // the canonical FunctionNode and its linkage name.
    std::string effective = name;
    {
        const std::string& ctxMod = currentFunctionNode
            ? currentFunctionNode->moduleName : "main";
        auto mvIt = moduleVisibility.find(ctxMod);
        if (mvIt != moduleVisibility.end()) {
            auto aIt = mvIt->second.importAliases.find(name);
            if (aIt != mvIt->second.importAliases.end()) {
                effective = aIt->second;
            }
        }
    }
    const std::string& lookupName = effective;
    auto cit = topLevelOverloads.find(lookupName);
    if (cit != topLevelOverloads.end() && cit->second.size() > 1) {
        std::string contextModule = currentFunctionNode
            ? currentFunctionNode->moduleName : "main";
        // 1. Strong preference: same module as the caller. Console's
        //    own `prompt_default` calling `input(...)` resolves here
        //    directly to console.input regardless of which other
        //    packages have the same function name.
        for (FunctionNode* f : cit->second) {
            if (f->moduleName == contextModule) return f;
        }
        // 2. Caller wrote `from X use { name }` — pick the
        //    candidate whose package prefix matches the source
        //    the user explicitly named.
        //
        //    The user-written source ("html") rarely equals the
        //    canonical moduleName ("html.src.tag.index") because
        //    Sema derives moduleName from the file path. A prefix
        //    match keeps the comparison working: a candidate from
        //    "html.<anything>" matches a `from html use { ... }`
        //    import.
        auto pkgOf = [](const std::string& m) -> std::string {
            auto dot = m.find('.');
            return dot == std::string::npos ? m : m.substr(0, dot);
        };
        auto mvIt = moduleVisibility.find(contextModule);
        if (mvIt != moduleVisibility.end()) {
            auto srcIt = mvIt->second.visibleSymbolSources.find(name);
            if (srcIt != mvIt->second.visibleSymbolSources.end()) {
                const std::string& src = srcIt->second;
                std::string srcPkg = pkgOf(src);
                // Same module first, compared loosely (`encoding.hex` vs
                // `Encoding_Hex` / `encoding.hex.index`); only then any
                // module of the same package. The package match alone sent
                // `hex` (`encode` from encoding.hex) and `b64` (`encode`
                // from encoding.base64) to the same function.
                auto norm = [](std::string m) {
                    for (auto& ch : m) ch = (ch == '_' || ch == '/') ? '.' : (char)std::tolower((unsigned char)ch);
                    const std::string idx = ".index";
                    if (m.size() > idx.size() && m.compare(m.size() - idx.size(), idx.size(), idx) == 0)
                        m = m.substr(0, m.size() - idx.size());
                    return m;
                };
                for (FunctionNode* f : cit->second)
                    if (f->moduleName == src || norm(f->moduleName) == norm(src)) return f;
                for (FunctionNode* f : cit->second)
                    if (pkgOf(f->moduleName) == srcPkg) return f;
            }
            for (FunctionNode* f : cit->second) {
                if (mvIt->second.visibleModules.count(f->moduleName))
                    return f;
            }
        }
        // 3. Fallback: any visible candidate.
        for (FunctionNode* f : cit->second) {
            if (isVisible(name, f->moduleName, contextModule)) return f;
        }
        // 4. No clear winner — fall through to the single-slot
        //    entry below, which preserves the historical
        //    last-write-wins behaviour for cases that worked
        //    before this disambiguation existed.
    }
    // The source name, not the alias: `from m use { encode as b64 }` with
    // a single `encode` around made `b64(...)` "undefined".
    auto it = methodRegistry[""].find(lookupName);
    return it == methodRegistry[""].end() ? nullptr : it->second;
}

void Sema::enterScope() { scopeStack.push_back({}); }
void Sema::exitScope()
{
    if (scopeStack.empty()) return;
    scopeStack.pop_back();
}

void Sema::defineVariable(const std::string &name, const std::string &type, bool isConst, bool isParam)
{
    if (scopeStack.empty())
        enterScope();
    scopeStack.back()[name] = VarInfo{canonIntType(type), isConst, false, isParam, currentFilePath};
}

void Sema::recordUsage(const std::string& name, Node* at, const std::string& ref, const std::string& owner,
                       const std::string& declFile)
{
    if (!at || at->line <= 0 || (currentFunctionNode && currentFunctionNode->isSpecialization)) return;
    usages.push_back({name, currentScope, at->filePath, at->line, at->col, ref, owner, declFile});
}

std::string Sema::resolveVariable(const std::string &name, Node* at)
{
    // Every identifier reference Sema actually evaluates lands here, and
    // is recorded for `--symbols-json`'s usage table (the LSP's references
    // and rename): at `at`, the identifier's own node — `lastNode` is only
    // a fallback (it's whatever was checked last: in `f(n)`, `n`), with
    // what the name refers to (a local of this function, a top-level name).
    Node* pos = at ? at : lastNode;

    // 1. Check local scopes first.
    // Single find() per scope avoids the double-lookup (count + [] pattern)
    // — resolveVariable is hit on every identifier reference, so this is hot.
    for (int i = scopeStack.size() - 1; i >= 0; i--) {
        auto it = scopeStack[i].find(name);
        if (it != scopeStack[i].end()) {
            it->second.used = true;
            if (it->second.type.rfind("MODULE$", 0) == 0)
                recordUsage(name, pos, "import", it->second.type.substr(7));     // (`ui` of `ui.Button`: the module)
            else
                recordUsage(name, pos, (fnScopeBase >= 0 && i >= fnScopeBase) ? "local" : "module");
            return it->second.type;
        }
    }

    // 2. Check Global Module Aliases
    auto gmaIt = globalModuleAliases.find(name);
    if (gmaIt != globalModuleAliases.end()) return gmaIt->second;

    std::string contextModule = contextModuleName();

    if (structRegistry.count(name))
    {
        StructNode *s = structRegistry[name];
        if (!isVisible(name, s->moduleName, contextModule))
            fatalError("symbol '" + name + "' (from '" + s->moduleName + "') is not visible here — did you 'use' it?");
        recordUsage(name, pos, "module");
        return name;
    }

    if (FunctionNode* f = lookupTopLevel(name))
    {
        if (!isVisible(name, f->moduleName, contextModule))
            fatalError("function '" + name + "' (from '" + f->moduleName + "') is not visible here — did you 'use' it?");
        recordUsage(name, pos, "module");
        std::string ret = f->returnType;
        return ret.empty() ? "void" : ret;
    }

    // Builtins
    if (name == "print" || name == "printf" || name == "free" || name == "exit"
        || name == "write" || name == "writeln")
        return "void";
    if (name == "type" || name == "str")
        return "String";
    if (name == "char_at")
        return "String";
    if (name == "set_char_at")
        return "void";
    if (name == "malloc" || name == "realloc")
        return "Any";
    if (name == "strlen")
        return "Int";
    // File I/O builtins — match selfhost compiler's lowering
    // shape. read_file(path) → String (entire file contents,
    // empty on open failure); write_file(path, content) → Int
    // (0 on success, byte-count fwrite returned).
    if (name == "read_file")
        return "String";
    if (name == "write_file")
        return "Int";
    // argv access — selfhost-side lowers via stashed globals
    // populated by the wrapper main(argc, argv); C++ side
    // forwards to the existing Sys_arg_count / Sys_arg_get
    // runtime helpers. Both compilers expose the same names.
    if (name == "arg_count")
        return "Int";
    if (name == "arg_get")
        return "String";
    // stderr-routed counterpart of print(). Lowers to
    // write(2, s, strlen(s)) + write(2, "\n", 1) on both
    // compilers so diagnostics don't pollute stdout when
    // IR is piped to a file.
    if (name == "eprint")
        return "Int";
    // Efficient list-of-strings concatenation. Single
    // sum-strlen + malloc + memcpy pass — replaces the
    // O(N²) `out + line + "\n"` accumulation in selfhost's
    // codegen `cg.out` buffer.
    if (name == "_str_join")
        return "String";
        
    // --- NEW: Super keyword support ---
    if (name == "super") {
        if (!currentClass.empty() && structRegistry.count(currentClass) && !structRegistry[currentClass]->parents.empty()) {
            return structRegistry[currentClass]->parents[0];
        }
        return "void";
    }
    // ----------------------------------

    if (!currentClass.empty())
    {
        if (auto* fn = findMethod(currentClass, currentClass + "_" + name)) {
            const std::string& ret = fn->returnType;
            return ret.empty() ? "void" : ret;
        }
    }

    reportError("undefined variable or function '" + name + "'",
                suggestNames(name));
    return "unknown";  // allow analysis to continue
}

// The type of field `field` across every struct that has one (a read or
// write on an untyped value dispatches over them at runtime): that type
// when they all agree, "Any" when they differ, "" when no struct has it.
std::string Sema::dynamicFieldType(const std::string &field)
{
    static const std::set<std::string> runtimeTypes = {
        "String", "List", "Map", "Set", "Queue", "Bytes", "Tuple", "Any", "File", "Callable", "Task"};
    std::set<std::string> fieldTypes;
    for (const auto& [sName, sNode] : structRegistry) {
        if (runtimeTypes.count(sName)) continue;
        std::string ft = resolveMember(sName, field);
        if (ft == "unknown" || ft == "method") continue;
        if (sNode && std::find(sNode->typeParams.begin(), sNode->typeParams.end(), baseType(ft))
                != sNode->typeParams.end()) ft = "Any";
        fieldTypes.insert(ft);
    }
    if (fieldTypes.empty()) return "";
    return fieldTypes.size() == 1 ? *fieldTypes.begin() : "Any";
}

std::string Sema::resolveMember(const std::string &sName, const std::string &mName)
{
    // Strip generic type args before lookup: "List[T]" -> "List"
    const std::string sBase = baseType(sName);

    // Tuple numeric index access: t.0, t.1, ...
    if (sBase == "Tuple" && !mName.empty()) {
        bool isNumeric = true;
        for (char c : mName) if (!std::isdigit((unsigned char)c)) { isNumeric = false; break; }
        if (isNumeric) return "Any";
    }

    // Built-in C-runtime struct fields (from types.h) with no Quirk-side declarations.
    // str.length, list.size etc. used as bare properties resolve correctly to "Int".
    static const std::map<std::string, std::map<std::string, std::string>> builtinFields = {
        {"String", {{"_length", "Int"}, {"_buffer", "Any"}}},
        {"List",   {{"_size",   "Int"}, {"_capacity", "Int"}}},
        {"Map",    {{"_size",   "Int"}, {"_capacity", "Int"}}},
        {"Tuple",  {{"_size", "Int"}}},
        {"File",   {{"_handle", "Any"}, {"is_open", "Bool"}}},
        {"Any",    {{"tag",    "Int"}, {"ival", "Int"}, {"dval", "Double"}}},
    };
    auto bIt = builtinFields.find(sBase);
    if (bIt != builtinFields.end()) {
        auto fIt = bIt->second.find(mName);
        if (fIt != bIt->second.end()) return fIt->second;
    }

    std::string lookupName = sBase;

    if (sBase == "int") lookupName = "Int";
    else if (sBase == "double") lookupName = "Double";
    else if (sBase == "bool") lookupName = "Bool";
    else if (sBase == "char") lookupName = "Char";
    else if (sBase == "string" || sBase == "cstring") lookupName = "String";

    if (!structRegistry.count(lookupName))
        return "unknown";

    auto searchMember = [&](const std::string& currentType, auto& self) -> std::string {
        auto sIt = structRegistry.find(currentType);
        if (sIt == structRegistry.end()) return "unknown";
        StructNode* st = sIt->second;

        for (const auto& f : st->fields)
            if (f.name == mName) return f.type;

        if (findMethod(currentType, currentType + "_" + mName))
            return "method";

        for (const std::string& parentName : st->parents) {
            std::string res = self(parentName, self);
            if (res != "unknown") return res;
        }
        return "unknown";
    };

    return searchMember(lookupName, searchMember);
}

std::string Sema::memberOwner(const std::string &sName, const std::string &mName)
{
    std::string lookupName = baseType(sName);
    auto search = [&](const std::string& currentType, auto& self) -> std::string {
        auto sIt = structRegistry.find(currentType);
        if (sIt == structRegistry.end()) return "";
        StructNode* st = sIt->second;
        for (const auto& f : st->fields)
            if (f.name == mName) return currentType;
        if (findMethod(currentType, currentType + "_" + mName)) return currentType;
        for (const std::string& parentName : st->parents) {
            std::string res = self(parentName, self);
            if (!res.empty()) return res;
        }
        return "";
    };
    return search(lookupName, search);
}

void Sema::checkWith(WithNode *node)
{
    lastNode = node;
    std::string resType = checkExpression(node->resource.get());
    if (!structRegistry.count(resType))
        fatalError("'with' resource must be a struct, got '" + resType + "'",
                   node->line, node->col, node->filePath);
    if (!findMethod(resType, resType + "___enter") ||
        !findMethod(resType, resType + "___exit"))
        fatalError("'" + resType + "' must implement __enter and __exit for use in 'with'",
                   node->line, node->col, node->filePath);
    enterScope();
    if (!node->varName.empty()) defineVariable(node->varName, resType);
    for (auto &stmt : node->body)
        checkStatement(stmt.get());
    exitScope();
}

void Sema::checkReturn(ReturnNode *node)
{
    std::string actual = node->expression ? checkExpression(node->expression.get()) : "void";
    std::string &target = currentFunctionNode->returnType;

    // If the declared return type is a generic type param (e.g. "T"), treat it as "Any"
    // for the purpose of compatibility checking (type erasure).
    if (typeAliases.count(target)) {
        const std::string resolved = typeAliases[target];
        if (resolved == "Any") return; // any return value satisfies a generic return type
    }

    // Infer return type from first return statement when no annotation given
    if (target == "auto" || target.empty())
    {
        target = actual;
        if (!currentFunctionNode->cls.empty())
            methodRegistry[currentFunctionNode->cls][currentFunctionNode->name]->returnType = actual;
        return;
    }

    // "void" here means checkFunction already defaulted it before seeing this return —
    // treat it as infer-able rather than crashing (handles duplicate file loads)
    if (target == "void" && actual != "void")
    {
        target = actual;
        if (!currentFunctionNode->cls.empty())
            methodRegistry[currentFunctionNode->cls][currentFunctionNode->name]->returnType = actual;
        return;
    }

    // `unknown`: the expression already reported its own error.
    if (actual != "unknown" && !isCompatibleTypes(target, actual))
    {
        std::string fn = currentFunctionNode->name;
        if (!currentFunctionNode->cls.empty() && fn.rfind(currentFunctionNode->cls + "_", 0) == 0)
            fn = currentFunctionNode->cls + "." + fn.substr(currentFunctionNode->cls.size() + 1);
        fatalError("cannot return '" + actual + "' from '" + fn + "', which returns '" + target + "'",
                   node->line, node->col, node->filePath);
    }
}