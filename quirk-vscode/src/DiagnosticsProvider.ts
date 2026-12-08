import * as vscode from 'vscode';
import * as fs from 'fs';
import * as path from 'path';
import { getDeadLines } from './DeadCodeProvider';
import { maskLine, maskLineWithState, TripleState } from './utils/maskLine';
import { resolveModulePath, findProjectRootFor, resolveQuirkHome } from './ImportProvider';
import { compilerReportedLines } from './CompilerService';

// Regex sources reused across pass-1 (for the current doc) and the
// exports scanner (for referenced modules). Kept as strings so we
// can compile flavours (`gm` for the module scanner, `m` inline).
const EXPORT_DECL_RE_SRC =
    '^\\s*(?:extern\\s+|async\\s+)?(?:define|def|init|struct|enum|type|interface)\\s+([a-zA-Z_]\\w*)';
const REEXPORT_RE_SRC =
    '^\\s*from\\s+[.a-zA-Z0-9_/]+\\s+use\\s+\\{([^}]*)\\}';

// Read a Quirk module file and return the set of names it exports:
// top-level `define/struct/enum/type/interface` declarations plus
// symbols it re-exports via its own single-line
// `from X use { … }` imports. Enum variants (both inline and
// multi-line) are also included so a `from typing use { Some }`
// on a tagged-union type resolves.
//
// Returns null when the file can't be read (module path resolves
// but disk read fails — treat as "no info", not "missing symbol").
function collectModuleExports(filePath: string): Set<string> | null {
    let content: string;
    try {
        content = fs.readFileSync(filePath, 'utf-8');
    } catch {
        return null;
    }
    const exports = new Set<string>();
    // Direct declarations.
    const declRe = new RegExp(EXPORT_DECL_RE_SRC, 'gm');
    let m: RegExpExecArray | null;
    while ((m = declRe.exec(content)) !== null) exports.add(m[1]);

    // Module-level constant bindings: `NAME := value` or `NAME: T = value`
    // at brace-depth 0. Import-check missed these — a file exporting
    // `DIM := "\x1b[2m"` looked like it exported nothing but the
    // `define`d functions, so `from .format use { DIM }` false-warned.
    //
    // Depth tracking is line-crude but plenty for module-level scans:
    // count `{` and `}` per line, only accept declarations while
    // depth stays at 0. Multi-line strings would confuse this, but
    // the export sanity check tolerates false-positives (an over-broad
    // export set only silences real name-typo diagnostics on this
    // file, not on its consumers).
    {
        const lines = content.split(/\r?\n/);
        let depth = 0;
        const constRe = /^\s*(?:const\s+)?([A-Za-z_]\w*)\s*(?::\s*[A-Za-z0-9_.?|&\s\[\]]+\s*)?\s*(?::=|=(?!>))/;
        for (const line of lines) {
            if (depth === 0) {
                const cm = constRe.exec(line);
                if (cm) exports.add(cm[1]);
            }
            for (const ch of line) {
                if (ch === '{') depth++;
                else if (ch === '}') depth = Math.max(0, depth - 1);
            }
        }
    }

    // Single-line re-exports.
    const reRe = new RegExp(REEXPORT_RE_SRC, 'gm');
    while ((m = reRe.exec(content)) !== null) {
        m[1].split(',').forEach(s => {
            const t = s.trim();
            if (t) exports.add(t);
        });
    }

    // Multi-line re-exports: `from X use {\n  a,\n  b\n}`. Simple state
    // machine — enter on a line whose right side has `use {` but no `}`,
    // collect names until the closing `}`.
    const lines = content.split(/\r?\n/);
    let capture = '';
    let capturing = false;
    for (const line of lines) {
        if (!capturing) {
            const openM = /^\s*from\s+[.a-zA-Z0-9_/]+\s+use\s+\{([^}]*)$/.exec(line);
            if (openM) { capture = openM[1]; capturing = true; }
        } else {
            const closeIdx = line.indexOf('}');
            if (closeIdx >= 0) {
                capture += ',' + line.slice(0, closeIdx);
                capture.split(',').forEach(s => {
                    const t = s.trim();
                    if (t) exports.add(t);
                });
                capture = '';
                capturing = false;
            } else {
                capture += ',' + line;
            }
        }
    }

    // Enum variants (inline + multi-line).
    const inlineEnum = /^\s*enum\s+[a-zA-Z_]\w*\s*(?:\([^)]*\))?\s*\{([^}]*)\}/gm;
    while ((m = inlineEnum.exec(content)) !== null) {
        m[1].split(/[,\s]+/).forEach(v => {
            const name = v.split('=')[0].trim();
            if (/^[a-zA-Z_]\w*$/.test(name)) exports.add(name);
        });
    }
    // Multi-line enums.
    let inEnum = false;
    for (const line of lines) {
        const openM = /^\s*enum\s+[a-zA-Z_]\w*/.exec(line);
        if (!inEnum && openM && !line.includes('}')) { inEnum = true; continue; }
        if (inEnum) {
            if (line.includes('}')) { inEnum = false; continue; }
            const v = /^\s*([a-zA-Z_]\w*)/.exec(line);
            if (v) exports.add(v[1]);
        }
    }

    // Tagged-union variants: `type Result = Ok(...) | Err(...)`.
    const tuRe = /^\s*type\s+[A-Za-z_]\w*(?:\[[^\]]*\])?\s*=\s*(.+)$/gm;
    while ((m = tuRe.exec(content)) !== null) {
        m[1].split('|').forEach(arm => {
            const nm = /^\s*([A-Za-z_]\w*)/.exec(arm);
            if (nm) exports.add(nm[1]);
        });
    }
    return exports;
}

const KEYWORDS = new Set([
    'define', 'struct', 'if', 'else', 'elif', 'while', 'for', 'in',
    'return', 'break', 'continue', 'use', 'from', 'with', 'as',
    'extern', 'true', 'false', 'null', 'del', 'init', 'def',
    'const', 'ref', 'try', 'catch', 'throw', 'assert', 'async', 'await', 'finally', 'and', 'or', 'not', 'super', 'enum',
    'match', 'case', '_', 'where', 'is',
    'fn', 'nonlocal', 'global', 'interface', 'extend'
]);

const BUILTINS = new Set([
    'print', 'printf', 'type', 'exit', 'String', 'List', 'Map',
    'File', 'Int', 'Double', 'Bool', 'Any', 'void', 'Callable', 'Tuple',
    'Self',  // type placeholder in interface methods
    'Printable', 'Equatable', 'Comparable', 'Hashable',
    'Parseable', 'Sizeable', 'Iterable', 'Iterator', 'Representable', 'Primitive', // built-in typing interfaces
    'ListIterator', 'MapIterator', 'MapPairIterator', 'TupleIterator', 'SetIterator', 'QueueIterator', 'StringIterator',
    'Set', 'Queue',
    'true', 'false', 'null',
    'Exception', 'TypeError', 'ValueError', 'IndexError', 'KeyError',
    'IOError', 'FileNotFoundError', 'RuntimeError', 'NotImplementedError',
    'SocketError', 'ZeroDivisionError', 'AssertionError', 'NullError', 'WhereConditionError',
    'CancelledError',   // a cancelled async task (typing)
]);

// `define name(params) ...` with the parameter list found by matching
// parentheses — a regex `\(([^)]*)\)` stopped at the first `)`, so a default
// like `color: Int = window.rgb(76, 141, 255)` cut the list short and every
// later parameter was "not defined". Same shape as a RegExpExecArray:
// [0] the signature, [1] the name, [2] the parameter text.
function matchSignature(s: string): RegExpExecArray | null {
    const head = /^\s*(?:extern\s+|async\s+)?(?:define|def|init)\s+([a-zA-Z_]\w*)\s*(?:\[[^\]]*\]\s*)?\(/.exec(s);
    if (!head) return null;
    const start = head.index + head[0].length;
    let depth = 1;
    let k = start;
    for (; k < s.length; k++) {
        const c = s[k];
        if (c === '(' || c === '[' || c === '{') depth++;
        else if (c === ')' || c === ']' || c === '}') {
            depth--;
            if (depth === 0) break;
        }
    }
    if (depth !== 0) return null;
    const res = [s.slice(head.index, k + 1), head[1], s.slice(start, k)] as unknown as RegExpExecArray;
    res.index = head.index;
    res.input = s;
    return res;
}

export function refreshDiagnostics(doc: vscode.TextDocument, quirkDiagnostics: vscode.DiagnosticCollection): void {
    if (doc.languageId !== 'quirk') return;

    const deadLines = getDeadLines(doc);
    const diagnostics: vscode.Diagnostic[] = [];
    const text = doc.getText();
    const lines = text.split(/\r?\n/);

    // Import resolution context — cached for the whole pass over the file.
    const docPath = doc.uri.fsPath;
    const projectRootForImports = findProjectRootFor(docPath);
    const homeForImports = resolveQuirkHome(projectRootForImports);
    const reportUnresolvedImport = (lineIdx: number, line: string, modulePath: string) => {
        if (resolveModulePath(projectRootForImports, docPath, modulePath)) return;
        const pos = line.indexOf(modulePath);
        if (pos < 0) return;
        const range = new vscode.Range(lineIdx, pos, lineIdx, pos + modulePath.length);
        const hint = homeForImports
            ? ` (checked QUIRK_HOME=${homeForImports})`
            : ` (no venv detected — activate one or run \`quirk install\`)`;
        diagnostics.push(new vscode.Diagnostic(
            range,
            `Cannot resolve module '${modulePath}'${hint}`,
            vscode.DiagnosticSeverity.Warning,
        ));
    };

    // Cache module-export sets across all `from X use { ... }` lines in
    // this document — resolving + reading + scanning each referenced
    // module isn't free, and the same module is often imported multiple
    // times in the same file.
    const exportsCache = new Map<string, Set<string> | null>();
    const exportsForModule = (modulePath: string): Set<string> | null => {
        if (exportsCache.has(modulePath)) return exportsCache.get(modulePath)!;
        const resolved = resolveModulePath(projectRootForImports, docPath, modulePath);
        if (!resolved) { exportsCache.set(modulePath, null); return null; }
        const set = collectModuleExports(resolved);
        exportsCache.set(modulePath, set);
        return set;
    };

    // A package's files are compiled together, so inside a package
    // (`packages/`, `lib/quirk/`, `stdlib/`) the types, union arms and
    // enum variants of the sibling files are visible (typing/option.quirk
    // uses `Result`, `Ok`, `Err` from result.quirk).
    const siblingTypeNames = (): string[] => {
        const out: string[] = [];
        if (!docPath || !/[\\/](?:packages|stdlib|lib[\\/]quirk)[\\/]/.test(docPath)) return out;
        const dir = path.dirname(docPath);
        let entries: string[] = [];
        try { entries = fs.readdirSync(dir); } catch { return out; }
        for (const name of entries) {
            if (!/\.(quirk|qk)$/.test(name) || path.join(dir, name) === docPath) continue;
            let text = '';
            try { text = fs.readFileSync(path.join(dir, name), 'utf-8'); } catch { continue; }
            const declRe = /^(?:struct|enum|interface|type)\s+([A-Za-z_]\w*)/gm;
            let m: RegExpExecArray | null;
            while ((m = declRe.exec(text)) !== null) out.push(m[1]);
            // `type Name[T] = Arm(...) | Other` — the arms.
            const tuRe = /^type\s+[A-Za-z_]\w*(?:\[[^\]]*\])?\s*=\s*(.+)$/gm;
            while ((m = tuRe.exec(text)) !== null) {
                for (const arm of m[1].split('|')) {
                    const a = /^\s*([A-Za-z_]\w*)/.exec(arm);
                    if (a) out.push(a[1]);
                }
            }
            // Enum variants, one per line or inline.
            const enumRe = /^enum\s+[A-Za-z_]\w*[^{]*\{([^}]*)\}/gm;
            while ((m = enumRe.exec(text)) !== null) {
                for (const v of m[1].split(/[\n,]/)) {
                    const a = /^\s*([A-Za-z_]\w*)/.exec(v);
                    if (a) out.push(a[1]);
                }
            }
        }
        return out;
    };

    // Top-level struct / enum / interface / type names a module declares.
    const typesCache = new Map<string, string[]>();
    const typesForModule = (modulePath: string): string[] => {
        const hit = typesCache.get(modulePath);
        if (hit) return hit;
        const out: string[] = [];
        const resolved = resolveModulePath(projectRootForImports, docPath, modulePath);
        if (resolved) {
            try {
                const text = fs.readFileSync(resolved, 'utf-8');
                const re = /^(?:struct|enum|interface|type)\s+([A-Za-z_]\w*)/gm;
                let m: RegExpExecArray | null;
                while ((m = re.exec(text)) !== null) out.push(m[1]);
            } catch { /* unreadable: nothing */ }
        }
        typesCache.set(modulePath, out);
        return out;
    };

    // Validate every `{ name1, name2 }` list against the target module's
    // real exports. Fires when a name isn't defined + isn't re-exported
    // + isn't an enum variant / tagged-union arm. Skipped silently when
    // the module can't be resolved or read (the resolver-warning path
    // above already flagged it).
    const reportUnknownExports = (lineIdx: number, line: string,
                                  modulePath: string, symbolsBlock: string) => {
        const exports = exportsForModule(modulePath);
        if (!exports) return;   // no info — don't over-warn
        for (const raw of symbolsBlock.split(',')) {
            const symbol = raw.trim().split(/\s+as\s+/)[0].trim();
            if (!symbol || !/^[a-zA-Z_]\w*$/.test(symbol)) continue;
            if (exports.has(symbol)) continue;
            const pos = line.indexOf(symbol);
            if (pos < 0) continue;
            diagnostics.push(new vscode.Diagnostic(
                new vscode.Range(lineIdx, pos, lineIdx, pos + symbol.length),
                `module '${modulePath}' does not export symbol '${symbol}'`,
                vscode.DiagnosticSeverity.Warning,
            ));
        }
    };

    const declarations = new Map<string, vscode.Range>();
    // Parallel index: for each declared identifier, a sorted-ascending list
    // of line numbers where it's declared. Lets the usage-tracking pass find
    // the nearest predecessor declaration via binary search in O(log K)
    // instead of an O(N) backward line scan per identifier reference.
    const declarationLinesByName = new Map<string, number[]>();
    // Declarations that never get an "unused" warning: function
    // parameters (a callback's signature often needs ones it ignores —
    // `define frame(w, events)` for window.run) and catch variables get a
    // hint instead (see Pass 3).
    const parameterDecls = new Set<string>();
    const catchDecls = new Set<string>();
    const recordDeclaration = (name: string, line: number, range: vscode.Range) => {
        declarations.set(`${line}_${name}`, range);
        let arr = declarationLinesByName.get(name);
        if (!arr) { arr = []; declarationLinesByName.set(name, arr); }
        // Pass-1 walks lines in ascending order so the array stays sorted
        // without an explicit insertion sort.
        if (arr.length === 0 || arr[arr.length - 1] < line) arr.push(line);
    };
    // Find the largest declared line `<= usageLine` for `name`, or -1.
    const nearestDeclLine = (name: string, usageLine: number): number => {
        const arr = declarationLinesByName.get(name);
        if (!arr || arr.length === 0) return -1;
        // Binary search for rightmost entry <= usageLine
        let lo = 0, hi = arr.length - 1, best = -1;
        while (lo <= hi) {
            const mid = (lo + hi) >> 1;
            if (arr[mid] <= usageLine) { best = arr[mid]; lo = mid + 1; }
            else hi = mid - 1;
        }
        return best;
    };
    const usages = new Set<string>();
    const fileGlobals = new Set<string>();
    for (const tn of siblingTypeNames()) fileGlobals.add(tn);
    // Module aliases brought into scope by `use X` (allow `X.foo(...)` only).
    const useAliases = new Set<string>();
    // Symbols brought in by `from X use { a, b }` (allow bare `a(...)`).
    const explicitImports = new Set<string>();
    const interfaceNames = new Set<string>([
        'Any', 'Printable', 'Equatable', 'Comparable', 'Hashable',
        'Parseable', 'Sizeable', 'Iterable', 'Iterator', 'Representable', 'Primitive',
    ]); // built-ins + names declared with `interface`
    const structNames = new Set<string>();    // names declared with `struct`

    let inDocBlock = false;

    // ==========================================
    // PASS 1: Collect Declarations & Globals
    // ==========================================
    let multiLineImport = "";
    let isReadingImport = false;
    let isReadingEnum = false;
    // Track brace depth so the top-level VarDecl detector below only
    // promotes names declared at module scope (depth 0) into fileGlobals.
    let pass1Depth = 0;
    // Track whether we're currently inside a `"""..."""` block. State
    // threads across lines so identifiers buried in multi-line string
    // content don't leak out as undefined-variable warnings.
    let pass1Triple: TripleState = { active: false, quote: '' };

    for (let i = 0; i < lines.length; i++) {
        const line = lines[i];
        const trimmed = line.trim();
        if (trimmed === '---') { inDocBlock = !inDocBlock; continue; }
        if (trimmed.startsWith('---') && trimmed.endsWith('---') && trimmed !== '---') continue;
        if (inDocBlock) continue;

        const ms = maskLineWithState(line, pass1Triple);
        pass1Triple = ms.state;
        const cleanLine = ms.masked;
        const lineStartDepth = pass1Depth;
        for (const c of cleanLine) {
            if (c === '{') pass1Depth++;
            else if (c === '}') pass1Depth--;
        }

        if (isReadingImport) {
            multiLineImport += " " + cleanLine;
            if (cleanLine.includes('}')) {
                const symbolsMatch = /\{([^}]*)\}/.exec(multiLineImport);
                const fromM = /^\s*from\s+([.a-zA-Z0-9_/]+)/.exec(multiLineImport);
                if (symbolsMatch) {
                    symbolsMatch[1].split(',').forEach(s => {
                        const trimmed = s.trim();
                        if (trimmed) { fileGlobals.add(trimmed); explicitImports.add(trimmed); }
                    });
                    if (fromM) reportUnknownExports(i, line, fromM[1], symbolsMatch[1]);
                }
                isReadingImport = false;
                multiLineImport = "";
            }
            continue;
        }

        // Enum block: collect name + all variants into fileGlobals.
        // Backed enums (v2.2.4+) declare variants with an explicit
        // backing literal: `Male = "male"` or `OK = 200`. The variant
        // regex matches an identifier with an optional `= <literal>`
        // suffix so the declaration site doesn't get flagged as a
        // bare identifier usage.
        if (isReadingEnum) {
            if (cleanLine.includes('}')) { isReadingEnum = false; }
            else {
                // `cleanLine` comes from `maskLine` which replaces string
                // contents with whitespace, so `Male = "male"` arrives
                // here as `Male =        `. The regex below accepts an
                // identifier, optionally followed by `= <anything>` to
                // end-of-line. Catches all three variant shapes:
                //    Male                  (unbacked)
                //    Male = "male"         (String-backed, after masking)
                //    OK = 200              (Int-backed)
                const variantMatch = /^\s*([a-zA-Z_]\w*)\s*(?:=.*)?$/.exec(cleanLine);
                if (variantMatch) fileGlobals.add(variantMatch[1]);
            }
            continue;
        }

        // `enum Name { ... }` OR `enum Name(BackingType) { ... }`.
        // The `(BackingType)` is the v2.2.4+ backed-enum form — the
        // regex deliberately allows it via the non-capturing
        // `(?:\([^)]*\))?` so both forms are recognised.
        const enumMatch = /^\s*enum\s+([a-zA-Z_]\w*)\s*(?:\([^)]*\))?\s*\{?/.exec(cleanLine);
        if (enumMatch) {
            fileGlobals.add(enumMatch[1]);
            // Collect inline variants (e.g. enum Small { A B C }). The
            // body content runs to the first `}` on the same line; if
            // there's no closing `}`, we're starting a multi-line enum
            // and pick up variants in the `isReadingEnum` branch above.
            const inlineBody = /\{([^}]*)\}/.exec(cleanLine);
            if (inlineBody) {
                // Per-variant: either a bare identifier or `Name = literal`.
                // Split on commas/whitespace, then strip any `= literal` tail.
                inlineBody[1].split(/[,\s]+/).forEach(v => {
                    const name = v.split('=')[0].trim();
                    if (/^[a-zA-Z_]\w*$/.test(name)) fileGlobals.add(name);
                });
            } else {
                isReadingEnum = true;
            }
            continue;
        }

        if (/^\s*from\s+.*use\s+\{/.test(cleanLine) && !cleanLine.includes('}')) {
            isReadingImport = true;
            multiLineImport = cleanLine;
            const fromMatch = /^\s*from\s+([.a-zA-Z0-9_/]+)/.exec(cleanLine);
            if (fromMatch) reportUnresolvedImport(i, line, fromMatch[1]);
            continue;
        }

        // Single-line `from X use { ... }` — validate the module path
        const fromInlineMatch = /^\s*from\s+([.a-zA-Z0-9_/]+)\s+(?:use|as)\b/.exec(cleanLine);
        if (fromInlineMatch) reportUnresolvedImport(i, line, fromInlineMatch[1]);

        let match = /^\s*use\s+([.a-zA-Z0-9_/]+)/.exec(cleanLine);
        if (match) {
            const alias = match[1].split(/[\.\/]/).pop();
            if (alias) { fileGlobals.add(alias); useAliases.add(alias); }
            reportUnresolvedImport(i, line, match[1]);
            // The module's types are usable unqualified too (`use process`
            // then `catch (e: ProcessError)`): the compiler registers struct
            // names globally.
            for (const tn of typesForModule(match[1])) fileGlobals.add(tn);
        }

        // from .path as alias — register the alias as a known global
        const fromAsMatch = /^\s*from\s+[.a-zA-Z0-9_/]+\s+as\s+([a-zA-Z_]\w*)/.exec(cleanLine);
        if (fromAsMatch) { fileGlobals.add(fromAsMatch[1]); useAliases.add(fromAsMatch[1]); }

        match = /^\s*from\s+([.a-zA-Z0-9_/]+)\s+use\s+\{([^}]*)\}/.exec(cleanLine);
        if (match) {
            match[2].split(',').forEach(s => {
                const trimmed = s.trim();
                if (trimmed) { fileGlobals.add(trimmed); explicitImports.add(trimmed); }
            });
            reportUnknownExports(i, line, match[1], match[2]);
        }

        // Type alias: `type Name = T` — register Name as global so the
        // usage site doesn't warn. Also handles the v2.4 tagged-union
        // shape: `type Result = Ok(value: Int) | Err(msg: String)` —
        // scan the RHS for `Identifier(` patterns and register each
        // variant constructor so `Ok(42)` / `Err("...")` / `case Ok =>`
        // don't false-flag as undefined. v2.4.1 also accepts a generic
        // parameter list — `type Option[T] = Some(value: T) | None()`.
        const typeAliasMatch1 = /^\s*type\s+([a-zA-Z_]\w*)\s*(?:\[([^\]]*)\])?\s*=(.*)$/.exec(cleanLine);
        if (typeAliasMatch1) {
            fileGlobals.add(typeAliasMatch1[1]);
            // Generic type params (`[T, E]`) become scope-local names
            // so payload type annotations `value: T` don't false-flag.
            if (typeAliasMatch1[2]) {
                typeAliasMatch1[2].split(',').forEach(tp => {
                    const t = tp.trim();
                    if (t) fileGlobals.add(t);
                });
            }
            const rhs = typeAliasMatch1[3];
            const variantRe = /\b([A-Z][a-zA-Z0-9_]*)\s*\(/g;
            let vm: RegExpExecArray | null;
            while ((vm = variantRe.exec(rhs)) !== null) {
                fileGlobals.add(vm[1]);
            }
            continue;
        }

        // Interface declaration: register the name + collect type params from extends clause
        const ifaceMatch = /^\s*interface\s+([a-zA-Z_]\w*)/.exec(cleanLine);
        if (ifaceMatch) { fileGlobals.add(ifaceMatch[1]); interfaceNames.add(ifaceMatch[1]); continue; }

        // Top-level mutable state: `counter := 0`, `name: Type = value`
        // at brace depth 0 becomes a module-level GlobalVariable and is
        // visible from every function. Only promote when the line starts
        // at module scope — inside a function body these are locals.
        if (lineStartDepth === 0) {
            // (`const PORT: Int = 3000` too)
            const topLevelDeclMatch = /^\s*(?:const\s+)?([a-zA-Z_]\w*)\s*(?::\s*[a-zA-Z_][\w\[\], ]*)?\s*:?=/.exec(cleanLine);
            if (topLevelDeclMatch) {
                const name = topLevelDeclMatch[1];
                if (!KEYWORDS.has(name) && !cleanLine.trimStart().startsWith('return')) {
                    fileGlobals.add(name);
                }
            }
        }

        match = /^\s*(?:extern\s+|async\s+)?(?:struct|define|def|init)\s+([a-zA-Z_]\w*)/.exec(cleanLine);
        if (match) {
            const name = match[1];
            fileGlobals.add(name);
            if (/^\s*(?:extern\s+)?struct\b/.test(cleanLine)) structNames.add(name);
            // Collect generic type params [T, U] so they're not flagged as "not defined"
            const typeParamMatch = /^\s*(?:extern\s+|async\s+)?(?:struct|define|def|init)\s+[a-zA-Z_]\w*\s*\[([^\]]+)\]/.exec(cleanLine);
            if (typeParamMatch) {
                typeParamMatch[1].split(',').forEach(tp => {
                    const t = tp.trim();
                    if (t) fileGlobals.add(t);
                });
            }
            if (name !== 'main' && !name.startsWith('__')) {
                const startIdx = cleanLine.indexOf(name, match.index);
                declarations.set(name, new vscode.Range(i, startIdx, i, startIdx + name.length));
            }
        }
    }

    // ==========================================
    // PASS 2: Detailed Scope & Usage Scan
    // ==========================================
    let locals = new Set<string>();
    const localTypes = new Map<string, string>(); // varName → inferred Quirk type
    inDocBlock = false;

    // Precompile regexes used inside the per-line loop
    const memberRegex = /\.\s*([a-zA-Z_]\w*)\b/g;
    const identRegex = /(?<!\.)\b([a-zA-Z_]\w*)\b/g;
    const restOfLineColonRe = /^:(?!=)/;

    // Robust brace-depth tracking replaces the buggy 'inStruct' regex logic
    let braceDepth = 0;
    let currentFuncDepth = -1;
    // The brace depth at which we opened a struct/enum/interface body,
    // or -1 if we're not currently inside one. This is what tells us
    // whether to skip declaration tracking on lines at braceDepth > 0.
    // Previously we assumed "any depth without a function context =
    // struct body", which false-positively skipped declarations inside
    // top-level `if / for / while` blocks in script-mode files.
    let structBodyDepth = -1;
    // Stack of outer (locals, funcDepth) pairs — pushed when we enter a
    // nested `define` inside another function body so the inner define's
    // params don't clobber the outer scope's locals. Popped when the inner
    // function's braces close. Without this, code like
    //     define main() {
    //         t1 := ...
    //         define helper() { ... }
    //         t2 := ...        // would falsely warn "t1 not defined"
    //     }
    // breaks scope tracking because we reset `locals` on every funcMatch.
    const scopeStack: { locals: Set<string>; depth: number }[] = [];
    let inMultiLineImport = false;
    // Same TripleState pattern as Pass 1, run on each line of Pass 2 to
    // hide triple-quoted content from the identifier scanner.
    let pass2Triple: TripleState = { active: false, quote: '' };
    // Brackets still open at the end of the previous line (multi-line calls).
    let bracketCarry: string[] = [];

    for (let i = 0; i < lines.length; i++) {
        const originalLine = lines[i];
        const trimmedOrig = originalLine.trim();
        if (trimmedOrig === '---') { inDocBlock = !inDocBlock; continue; }
        if (trimmedOrig.startsWith('---') && trimmedOrig.endsWith('---') && trimmedOrig !== '---') continue;
        if (inDocBlock) continue;

        const ms2 = maskLineWithState(originalLine, pass2Triple);
        pass2Triple = ms2.state;
        let maskedLine = ms2.masked;
        if (maskedLine.trim() === '') continue;

        // Skip import lines, tracking multi-line { } blocks so their braces don't skew braceDepth
        if (/^\s*(use|from)\b/.test(maskedLine)) {
            if (maskedLine.includes('{') && !maskedLine.includes('}')) inMultiLineImport = true;
            continue;
        }
        if (inMultiLineImport) {
            if (maskedLine.includes('}')) inMultiLineImport = false;
            continue;
        }

        const openBraces = (maskedLine.match(/\{/g) || []).length;
        const closeBraces = (maskedLine.match(/\}/g) || []).length;

        // Reset scope if we enter a new function (optional [T, U] generic params before `(`)
        // Single-line case first: `define foo(a, b) -> T { ... }` all on this line.
        let funcMatch = matchSignature(maskedLine);
        // Multi-line fallback: signature opens on this line but `)` lives on a
        // later line. Walk forward, joining as we go, until we find the close.
        // Without this, every parameter in a wrapped signature gets flagged
        // "not defined" because the regex never matches the full param list.
        if (!funcMatch) {
            const opener = /^\s*(?:extern\s+|async\s+)?(?:define|def|init)\s+([a-zA-Z_]\w*)\s*(?:\[[^\]]*\]\s*)?\(/.exec(maskedLine);
            if (opener) {
                let joined = maskedLine;
                // Cap the lookahead so a stray `define X(` without a close
                // can't pull us into the next thousand lines.
                const maxPeek = Math.min(lines.length, i + 30);
                for (let j = i + 1; j < maxPeek; j++) {
                    joined += ' ' + lines[j];
                    funcMatch = matchSignature(joined);
                    if (funcMatch) break;
                }
            }
        }
        if (funcMatch) {
            // Nested define inside another function body: the inner define
            // desugars to a local Callable binding (`name := fn(...) {...}`),
            // so its NAME is visible to the outer scope. Stash the outer
            // (locals, funcDepth) so we can restore them when the inner
            // body closes; meanwhile expose the inner function's name to
            // the outer scope's locals.
            if (currentFuncDepth !== -1 && !maskedLine.includes('extern')) {
                const innerName = funcMatch[1];
                locals.add(innerName);
                scopeStack.push({ locals, depth: currentFuncDepth });
            }
            locals = new Set<string>();
            if (!maskedLine.includes('extern')) {
                currentFuncDepth = braceDepth;
            }

            // Seed locals with generic type params [T, U] so they're valid inside body
            const typeParamBlock = /^\s*(?:extern\s+|async\s+)?(?:define|def|init)\s+[a-zA-Z_]\w*\s*\[([^\]]*)\]/.exec(maskedLine);
            if (typeParamBlock) {
                typeParamBlock[1].split(',').forEach(tp => {
                    const t = tp.trim();
                    if (t) locals.add(t);
                });
            }

            const isExtern = maskedLine.includes('extern');
            // Bodyless signatures (interface methods, forward decls) have no { on the line.
            // Params of bodyless functions are never "used" in Quirk source — don't track them.
            const isBodyless = !maskedLine.includes('{');
            const paramsStr = funcMatch[2];
            // Walk the parameter list with a paren/bracket depth counter
            // so default values that contain function calls or nested
            // generics (`headers: Map = Map()`, `body: List = [1, 2]`,
            // `cfg: Tuple = (1, 2)`) split correctly. The previous
            // regex used `\([^)]*\)` for the default's parens
            // alternative, which doesn't handle nesting and falls
            // through to a `[^,)]+` fallback that stops at the first
            // `)` of an inner call — collapsing the rest of the
            // signature into one unmatchable piece. Every parameter
            // after such a default got flagged "not defined" in the
            // editor even though the compiler accepted the code
            // fine. A small hand-coded scanner is simpler and
            // correct.
            const segments: string[] = [];
            {
                let depth = 0;
                let start = 0;
                for (let pi = 0; pi <= paramsStr.length; pi++) {
                    const ch = paramsStr[pi] ?? '';
                    if (ch === '(' || ch === '[' || ch === '{') depth++;
                    else if (ch === ')' || ch === ']' || ch === '}') depth--;
                    else if ((ch === ',' && depth === 0) || pi === paramsStr.length) {
                        const seg = paramsStr.slice(start, pi).trim();
                        if (seg) segments.push(seg);
                        start = pi + 1;
                    }
                }
            }
            const NAME_RE = /^(?:\.\.\.)?\s*([a-zA-Z_]\w*)/;
            for (const seg of segments) {
                const nameMatch = NAME_RE.exec(seg);
                if (!nameMatch) continue;
                const pName = nameMatch[1];
                locals.add(pName);

                // extern define and bodyless signatures are implemented outside Quirk source
                if (!isExtern && !isBodyless && pName !== 'self' && !BUILTINS.has(pName)) {
                    const startIdx = originalLine.indexOf(pName, funcMatch.index);
                    recordDeclaration(pName, i, new vscode.Range(i, startIdx, i, startIdx + pName.length));
                    parameterDecls.add(`${i}_${pName}`);
                }
            }
        }

        // Allow declaration tracking inside a function body OR anywhere at
        // the module level that isn't a struct/enum/interface body. The old
        // check ("braceDepth === 0 OR insideFunc") false-positively dropped
        // declarations from script-style top-level blocks — `if cmd == "x"
        // { site := "." }` at module level looked like "we're inside a
        // struct" because braceDepth > 0 and no function had been entered.
        //
        // Struct-body regions are tracked via structBodyDepth (see below);
        // that state is what we actually check to decide whether to skip
        // declaration lines like `field: Type` inside a struct body.
        const isInsideFunc = currentFuncDepth !== -1;
        const isInsideStructBody = structBodyDepth !== -1;

        // Enter a struct/enum/interface body when we see the header +
        // an opening brace on this line. Interfaces do declare method
        // signatures with parameter names that shouldn't be tracked as
        // top-level variables either.
        if (!isInsideFunc && !isInsideStructBody) {
            const structHeaderRe =
                /^\s*(?:extern\s+)?(?:struct|enum|interface)\s+[A-Za-z_]\w*\b/;
            if (structHeaderRe.test(maskedLine) && maskedLine.includes('{')) {
                // structBodyDepth is set to the depth we'll fall back to when
                // the matching `}` closes — i.e., the depth BEFORE the open
                // brace. `braceDepth += openBraces - closeBraces` runs at the
                // bottom of this iteration, so record the current value.
                structBodyDepth = braceDepth;
            }
        }

        // Collect named argument names: `ident =` directly inside a call's
        // parentheses. These are keyword arguments, not variable declarations.
        // The open brackets carry over from the lines above, so a named
        // argument on a continuation line of a multi-line call (`scale=...`,
        // `padding=36,`) is recognised too; inside a `{ }` (a lambda body in
        // the call) `x = ...` is code again.
        const namedArgNames = new Set<string>();
        const namedArgAt = new Set<number>();   // where each `name=` starts on the line
        {
            const stack = bracketCarry.slice();
            for (let ci = 0; ci < maskedLine.length; ci++) {
                const ch = maskedLine[ci];
                if (ch === '(' || ch === '[' || ch === '{') { stack.push(ch); continue; }
                if (ch === ')' || ch === ']' || ch === '}') { stack.pop(); continue; }
                if (stack.length > 0 && stack[stack.length - 1] === '(' && /[a-zA-Z_]/.test(ch) &&
                    (ci === 0 || !/[\w.]/.test(maskedLine[ci - 1]))) {
                    const m = /^([a-zA-Z_]\w*)\s*=(?![=>])/.exec(maskedLine.slice(ci));
                    if (m) { namedArgNames.add(m[1]); namedArgAt.add(ci); }
                }
            }
            bracketCarry = stack.length > 64 ? [] : stack;    // runaway (unbalanced) text: start over
        }

        // Collect comprehension variable names from ALL `for var1 (,var2) in` patterns on the line.
        // These are defined by the for-clause and are valid identifiers throughout the expression.
        const compVarNames = new Set<string>();
        {
            const cvRe = /\bfor\s+(?:ref\s+)?([a-zA-Z_]\w*)(?:\s*:\s*[A-Za-z_][\w.]*(?:\[[^\]]*\])?\??)?(?:\s*,\s*([a-zA-Z_]\w*)(?:\s*:\s*[A-Za-z_][\w.]*(?:\[[^\]]*\])?\??)?)?\s+in\b/g;
            let cvm;
            while ((cvm = cvRe.exec(maskedLine)) !== null) {
                compVarNames.add(cvm[1]);
                if (cvm[2]) compVarNames.add(cvm[2]);
            }
            // Also capture parenthesized for-destructuring: for (n, s) in
            const cvParenRe = /\bfor\s+\(([^)]+)\)\s+in\b/g;
            let cvpm;
            while ((cvpm = cvParenRe.exec(maskedLine)) !== null) {
                cvpm[1].split(',').forEach(part => {
                    const vn = part.trim();
                    if (vn && /^[a-zA-Z_]\w*$/.test(vn)) compVarNames.add(vn);
                });
            }
        }

        // Type alias lines don't declare runtime variables — skip assignment matching
        const isTypeAliasLine = /^\s*type\s+[a-zA-Z_]\w*\s*=/.test(maskedLine);

        if (isInsideFunc || !isInsideStructBody) {
            // Parenthesized for-destructuring: for (n, s) in pairs
            const forParenDestructMatch = /\bfor\s+\(([^)]+)\)\s+in\b/.exec(maskedLine);
            if (forParenDestructMatch) {
                forParenDestructMatch[1].split(',').forEach(part => {
                    const vName = part.trim();
                    if (vName && /^[a-zA-Z_]\w*$/.test(vName) && !locals.has(vName) && !KEYWORDS.has(vName) && !BUILTINS.has(vName)) {
                        locals.add(vName);
                        const startIdx = originalLine.indexOf(vName, forParenDestructMatch.index);
                        recordDeclaration(vName, i, new vscode.Range(i, startIdx, i, startIdx + vName.length));
                    }
                });
            }

            // Parenthesized tuple destructuring: (x, y) := expr
            const parenDestructMatch = /^\s*\(\s*([a-zA-Z_]\w*(?:\s*,\s*[a-zA-Z_]\w*)*)\s*\)\s*:=/.exec(maskedLine);
            if (parenDestructMatch) {
                parenDestructMatch[1].split(',').forEach(part => {
                    const vName = part.trim();
                    if (vName && !locals.has(vName) && !KEYWORDS.has(vName) && !BUILTINS.has(vName)) {
                        locals.add(vName);
                        const startIdx = originalLine.indexOf(vName);
                        recordDeclaration(vName, i, new vscode.Range(i, startIdx, i, startIdx + vName.length));
                    }
                });
            }

            // Bare tuple destructuring: x, y := expr  (two or more names before :=)
            const bareDestructMatch = /^\s*([a-zA-Z_]\w*(?:\s*,\s*[a-zA-Z_]\w*)+)\s*:=/.exec(maskedLine);
            if (bareDestructMatch && !parenDestructMatch) {
                bareDestructMatch[1].split(',').forEach(part => {
                    const vName = part.trim();
                    if (vName && !locals.has(vName) && !KEYWORDS.has(vName) && !BUILTINS.has(vName)) {
                        locals.add(vName);
                        const startIdx = originalLine.indexOf(vName);
                        recordDeclaration(vName, i, new vscode.Range(i, startIdx, i, startIdx + vName.length));
                    }
                });
            }

            const assignMatch = !isTypeAliasLine ? /(?<!\.)\b([a-zA-Z_]\w*)\s*(?::\s*([a-zA-Z0-9_.?]+))?\s*(?::=|=(?!>)|\+=|-=|\*=|\/=)/.exec(maskedLine) : null;
            if (assignMatch && !parenDestructMatch && !bareDestructMatch) {
                const vName = assignMatch[1];
                // If `name` is already a module-level global, this is a
                // reassignment (`counter = counter + 1`), not a fresh
                // declaration. Without this guard the global's original
                // declaration is flagged as "unused" because every read
                // gets attributed to the newly-recorded local at this line.
                const assignOp = assignMatch[0].includes(':=') ? ':=' : '=';
                const isReassignmentOfGlobal = assignOp === '=' && fileGlobals.has(vName);
                if (!isReassignmentOfGlobal &&
                    !namedArgNames.has(vName) && !locals.has(vName) &&
                    !KEYWORDS.has(vName) && !BUILTINS.has(vName)) {
                    locals.add(vName);
                    const startIdx = originalLine.indexOf(vName);
                    recordDeclaration(vName, i, new vscode.Range(i, startIdx, i, startIdx + vName.length));
                }
                // Infer type from explicit annotation or RHS
                if (!localTypes.has(vName)) {
                    const rhs = maskedLine.slice((assignMatch.index ?? 0) + assignMatch[0].length).trim();
                    const explicitType = assignMatch[2];
                    if (explicitType && explicitType !== 'void') {
                        localTypes.set(vName, explicitType);
                    } else if (rhs.startsWith('"'))                  { localTypes.set(vName, 'String'); }
                    else if (/^\d+\.\d/.test(rhs))                   { localTypes.set(vName, 'Double'); }
                    else if (/^\d/.test(rhs))                        { localTypes.set(vName, 'Int'); }
                    else if (/^(?:true|false)\b/.test(rhs))          { localTypes.set(vName, 'Bool'); }
                    else if (rhs.startsWith("'"))                    { localTypes.set(vName, 'String'); }
                    else if (rhs.startsWith('['))                     { localTypes.set(vName, 'List'); }
                    else if (rhs.startsWith('{'))                    { localTypes.set(vName, 'Map'); }
                    else if (rhs.startsWith('('))                    { localTypes.set(vName, 'Tuple'); }
                    else {
                        // x := receiver.method(...)
                        const mCall = /^([a-zA-Z0-9_]+)\.([a-zA-Z0-9_]+)\s*\(/.exec(rhs);
                        if (mCall) {
                            const recvType = localTypes.get(mCall[1]);
                            if (recvType) {
                                const methodReturnTypes: Record<string, Record<string, string>> = {
                                    String: { upper:'String', lower:'String', trim:'String', replace:'String',
                                              split:'List', lines:'List', to_int:'Int', to_float:'Double',
                                              to_bool:'Bool', find:'Int', count:'Int',
                                              contains:'Bool', startswith:'Bool', endswith:'Bool', distance:'Int',
                                              substring:'String', join:'String', reverse:'String', encode:'String' },
                                    List:   { join:'String', find:'Any', any:'Bool', all:'Bool', get:'Any' },
                                    Map:    { get:'Any', keys:'List', values:'List', has:'Bool' },
                                    Tuple:  { length:'Int', get:'Any' },
                                };
                                const ret = methodReturnTypes[recvType]?.[mCall[2]];
                                if (ret) localTypes.set(vName, ret);
                            }
                        }
                    }
                }
            }

            const withMatch = /\bwith\b.*\bas\s+([a-zA-Z_]\w*)/.exec(maskedLine);
            if (withMatch) {
                const vName = withMatch[1];
                if (!locals.has(vName)) {
                    locals.add(vName);
                    const startIdx = originalLine.indexOf(vName, withMatch.index + 4);
                    recordDeclaration(vName, i, new vscode.Range(i, startIdx, i, startIdx + vName.length));
                }
            }

            const forMatch = /\bfor\s+(?:ref\s+)?([a-zA-Z_]\w*)(?:\s*:\s*[A-Za-z_][\w.]*(?:\[[^\]]*\])?\??)?(?:\s*,\s*([a-zA-Z_]\w*)(?:\s*:\s*[A-Za-z_][\w.]*(?:\[[^\]]*\])?\??)?)?\s+in\s+([a-zA-Z0-9_"'\[]+)/.exec(maskedLine);
            if (forMatch) {
                const vName = forMatch[1];
                if (!locals.has(vName)) {
                    locals.add(vName);
                    const startIdx = originalLine.indexOf(vName, forMatch.index);
                    recordDeclaration(vName, i, new vscode.Range(i, startIdx, i, startIdx + vName.length));
                }
                if (forMatch[2]) {
                    const vName2 = forMatch[2];
                    if (!locals.has(vName2)) {
                        locals.add(vName2);
                        const startIdx2 = originalLine.indexOf(vName2, forMatch.index + forMatch[1].length);
                        recordDeclaration(vName2, i, new vscode.Range(i, startIdx2, i, startIdx2 + vName2.length));
                    }
                }
                // Infer element type from the iterable
                const iterable = forMatch[3];
                if (iterable.startsWith('"') || iterable.startsWith("'")) {
                    localTypes.set(vName, 'String');
                } else {
                    const iterType = localTypes.get(iterable);
                    if (iterType === 'String') localTypes.set(vName, 'String');
                    else if (iterType === 'List') localTypes.set(vName, 'Any');
                }
            }

            const catchMatch = /\bcatch\s*\(\s*([a-zA-Z_]\w*)\s*:\s*([a-zA-Z_][\w.]*)/.exec(maskedLine);
            if (catchMatch) {
                const vName = catchMatch[1];
                if (!locals.has(vName)) {
                    locals.add(vName);
                    const startIdx = originalLine.indexOf(vName, catchMatch.index);
                    recordDeclaration(vName, i, new vscode.Range(i, startIdx, i, startIdx + vName.length));
                    catchDecls.add(`${i}_${vName}`);
                }
                // e: WhereConditionError → WhereConditionError; e: window.WindowError → WindowError
                localTypes.set(vName, catchMatch[2].split('.').pop() || catchMatch[2]);
            }

            // Lambda params: fn(x: Int, y) => ... or fn(x) { ... }
            // The `...args` variadic prefix needs to be stripped before the
            // identifier regex sees it — otherwise the param name leaks out
            // as "not defined" everywhere it's referenced inside the body.
            const lambdaParamRegex = /\bfn\s*\(([^)]*)\)/g;
            let lambdaParamMatch;
            while ((lambdaParamMatch = lambdaParamRegex.exec(maskedLine)) !== null) {
                lambdaParamMatch[1].split(',').forEach(part => {
                    let pName = part.trim().split(':')[0].trim();
                    if (pName.startsWith('...')) pName = pName.slice(3).trim();
                    if (pName && /^[a-zA-Z_]\w*$/.test(pName)) {
                        locals.add(pName);
                    }
                });
            }

            // Match-arm bindings introduced by `case x =>`, `case x if …`,
            // or `case (a, b) =>` (tuple destructure). These names live for
            // the rest of the arm — registering them as locals keeps the
            // guard expression and body free of phantom "not defined" warnings.
            // Single lowercase identifier:
            const caseBindRe = /\bcase\s+([a-z_]\w*)\s*(?:if\b|=>|\{)/g;
            let cbm;
            while ((cbm = caseBindRe.exec(maskedLine)) !== null) {
                const n = cbm[1];
                if (KEYWORDS.has(n) || BUILTINS.has(n)) continue;
                if (n === '_' || n === 'true' || n === 'false' || n === 'null') continue;
                locals.add(n);
            }
            // Tuple destructure:
            const caseTupleRe = /\bcase\s*\(([^)]+)\)\s*(?:if\b|=>|\{)/g;
            let ctm;
            while ((ctm = caseTupleRe.exec(maskedLine)) !== null) {
                ctm[1].split(',').forEach(part => {
                    const n = part.trim();
                    if (n && /^[a-z_]\w*$/.test(n) && !KEYWORDS.has(n)) locals.add(n);
                });
            }
            // Type narrow with as-bind: `case Variant as v` / `case T1 | T2 as v`.
            // Compiler-side this narrows `v` to the matched type for
            // the rest of the arm. Register `v` as a local so the
            // body's `v.field` access doesn't false-flag as undefined.
            const caseAsRe = /\bcase\s+[A-Z][\w\s|]*\s+as\s+([a-z_]\w*)\s*(?:if\b|=>|\{)/g;
            let cam;
            while ((cam = caseAsRe.exec(maskedLine)) !== null) {
                const n = cam[1];
                if (!KEYWORDS.has(n) && !BUILTINS.has(n)) locals.add(n);
            }
        }

        // where-clause generic constraint check: warn if bound is a concrete struct, not an interface
        if (/^\s*(?:extern\s+|async\s+)?(?:define|def|struct)\b/.test(maskedLine)) {
            const whereIdx = maskedLine.indexOf(' where ');
            if (whereIdx !== -1) {
                const whereClause = maskedLine.slice(whereIdx + 7);
                const constraintRe = /[a-zA-Z_]\w*\s*:\s*([a-zA-Z_]\w*(?:\s*&\s*[a-zA-Z_]\w*)*)/g;
                let cm;
                while ((cm = constraintRe.exec(whereClause)) !== null) {
                    const bounds = cm[1].split(/\s*&\s*/);
                    for (const b of bounds) {
                        const bound = b.trim();
                        if (structNames.has(bound) && !interfaceNames.has(bound)) {
                            const boundIdx = originalLine.indexOf(bound, whereIdx);
                            if (boundIdx !== -1) {
                                diagnostics.push(new vscode.Diagnostic(
                                    new vscode.Range(i, boundIdx, i, boundIdx + bound.length),
                                    `'${bound}' is a concrete type, not an interface. Generic constraints should be interfaces.`,
                                    vscode.DiagnosticSeverity.Warning
                                ));
                            }
                        }
                    }
                }
            }
        }

        // Spread usage (...varName) and a range's end (0..last) count as
        // references (identRegex misses them due to its dot lookbehind)
        {
            const spreadRe = /\.\.\.?([a-zA-Z_]\w*)/g;
            let sm;
            while ((sm = spreadRe.exec(maskedLine)) !== null) {
                const ident = sm[1];
                if (!KEYWORDS.has(ident) && !BUILTINS.has(ident)) {
                    usages.add(ident);
                    const k = nearestDeclLine(ident, i);
                    if (k !== -1) usages.add(`${k}_${ident}`);
                }
            }
        }

        memberRegex.lastIndex = 0;
        let memMatch;
        while ((memMatch = memberRegex.exec(maskedLine)) !== null) {
            usages.add(memMatch[1]);
        }

        identRegex.lastIndex = 0;
        let match;

        while ((match = identRegex.exec(maskedLine)) !== null) {
            const ident = match[1];
            if (KEYWORDS.has(ident) || BUILTINS.has(ident)) continue;
            // The `name` of `f(name=...)` isn't a variable reference — but the
            // value can be one with the same name: `cookie(secure=secure)`.
            if (namedArgAt.has(match.index)) continue;
            if (compVarNames.has(ident)) {
                if (!locals.has(ident)) locals.add(ident);
                usages.add(ident);
                const k = nearestDeclLine(ident, i);
                if (k !== -1) usages.add(`${k}_${ident}`);
                continue;
            }

            // Prevent struct properties like "file: String" from triggering a warning
            const restOfLine = maskedLine.substring(match.index + ident.length);
            if (restOfLineColonRe.test(restOfLine)) continue;

            // Strict-import warning: calling `name(...)` where `name` is only
            // imported as a module via `use X` and not explicitly via
            // `from X use { name }`. Mirrors the compiler's hard error.
            // A declaration named like the module (`define json(self)` in a
            // file that does `use encoding.json`) isn't a call.
            const declaresIt = /\b(?:define|def|init)\s+$/.test(maskedLine.substring(0, match.index));
            if (useAliases.has(ident) && !explicitImports.has(ident) && /^\s*\(/.test(restOfLine) && !declaresIt) {
                const range = new vscode.Range(i, match.index, i, match.index + ident.length);
                diagnostics.push(new vscode.Diagnostic(
                    range,
                    `Cannot call module '${ident}' directly. Use '${ident}.foo(...)' or import explicitly with 'from ${ident} use { ${ident} }'.`,
                    vscode.DiagnosticSeverity.Warning,
                ));
            }

            const range = new vscode.Range(i, match.index, i, match.index + ident.length);

            if (declarations.get(ident)?.isEqual(range) || declarations.get(`${i}_${ident}`)?.isEqual(range)) {
                continue;
            }

            if (locals.has(ident) || fileGlobals.has(ident)) {
                usages.add(ident);
                const k = nearestDeclLine(ident, i);
                if (k !== -1) usages.add(`${k}_${ident}`);
            } else if (!deadLines.has(i)) {
                diagnostics.push(new vscode.Diagnostic(range, `'${ident}' is not defined.`, vscode.DiagnosticSeverity.Warning));
            }
        }

        // Adjust scope level
        braceDepth += openBraces - closeBraces;

        // If we drop back down to the brace level where the function started,
        // we have exited the function body. Pop the outer scope if one was
        // stashed (i.e. this was a nested define inside another function);
        // otherwise return to "no function" state.
        if (currentFuncDepth !== -1 && braceDepth <= currentFuncDepth && closeBraces > 0) {
            const outer = scopeStack.pop();
            if (outer) {
                locals             = outer.locals;
                currentFuncDepth   = outer.depth;
            } else {
                currentFuncDepth   = -1;
            }
        }

        // Exit struct/enum/interface body when braces close back to the
        // depth we opened at. Note: structBodyDepth was set to the depth
        // BEFORE the opening `{`, so the closing brace lands us right at
        // that same depth.
        if (structBodyDepth !== -1 && braceDepth <= structBodyDepth && closeBraces > 0) {
            structBodyDepth = -1;
        }
    }

    // ==========================================
    // PASS 2.5: Dunder direct-call lint
    // ==========================================
    // `__get` / `__set` / `__add` / `__mul` / `__eq` etc. are magic
    // methods — they exist to be dispatched by bracket / operator
    // syntax, not to be called directly. `xs.__get(i)` reads worse
    // than `xs[i]`, and defining a struct's own `__get` only pays off
    // when someone uses `obj[key]`. Flag direct calls with an Info
    // diagnostic + concrete suggested alternative. Info severity so
    // the lint doesn't drown out real errors on the same line.
    const DUNDER_ALTS: Record<string, string> = {
        __get:  'use bracket syntax: `x[i]`',
        __set:  'use bracket-assign: `x[i] = v`',
        __add:  'use `+`',
        __sub:  'use `-`',
        __mul:  'use `*`',
        __div:  'use `/`',
        __mod:  'use `%`',
        __eq:   'use `==`',
        __ne:   'use `!=`',
        __lt:   'use `<`',
        __le:   'use `<=`',
        __gt:   'use `>`',
        __ge:   'use `>=`',
        __iter: 'use `for x in …` (loops call this automatically)',
        __has_next: 'iterate with `for x in …` instead of calling manually',
        __next:     'iterate with `for x in …` instead of calling manually',
        __str:  'use string concat: `"" + x` or interpolation `"${x}"`',
        __repr: 'use `repr(x)`',
        __hash: 'hashing happens automatically when x is a Map key or Set element',
    };
    // Match `<receiver>.__name(`. The receiver capture is used to
    // exempt `self` — calling your own dunder from another method
    // is the canonical stdlib pattern (e.g. `List.first()` calls
    // `self.__get(0)`; there's no bracket syntax available on
    // `self` inside a method body).
    const dunderCallRe = /(\w+)\s*\.(__[a-z_][a-z0-9_]*)\s*\(/g;
    let lintInDoc = false;
    for (let i = 0; i < lines.length; i++) {
        const line = lines[i];
        // Track `---` docstring fence state (same convention the other
        // passes use). Skip everything inside — docstring examples like
        // `xs.__get(0)` in stdlib prose aren't real calls.
        if (line.trim() === '---') { lintInDoc = !lintInDoc; continue; }
        if (lintInDoc) continue;
        if (deadLines.has(i)) continue;
        // Skip masked content (strings/comments) — same rule as other passes.
        const cleaned = maskLine(line);
        // Skip lines inside a method-declaring context (`define __get(self,...)`).
        // Those aren't calls, they're the definition of the magic method.
        if (/^\s*(?:extern\s+)?(?:define|def)\s+__/.test(cleaned)) continue;
        dunderCallRe.lastIndex = 0;
        let m: RegExpExecArray | null;
        while ((m = dunderCallRe.exec(cleaned)) !== null) {
            // m[1] captures `self` if the receiver is `self`; skip those —
            // calling your own dunder from another method is idiomatic.
            if (m[1] === 'self') continue;
            const dunder = m[2];
            const hint = DUNDER_ALTS[dunder];
            if (!hint) continue;
            // Range starts at the dunder name, not the leading `.` or `self`.
            const dotIdx = cleaned.indexOf('.' + dunder, m.index);
            if (dotIdx < 0) continue;
            const nameStart = dotIdx + 1;
            diagnostics.push(new vscode.Diagnostic(
                new vscode.Range(i, nameStart, i, nameStart + dunder.length),
                `avoid calling magic method '${dunder}' directly — ${hint}`,
                vscode.DiagnosticSeverity.Information,
            ));
        }
    }

    // ==========================================
    // PASS 3: Generate "Unused" Diagnostics
    // ==========================================
    declarations.forEach((range, key) => {
        // Only warn on unused LOCAL variables.
        if (/^\d+_/.test(key) && !usages.has(key)) {
            const cleanKey = key.replace(/^\d+_/, '');

            if (cleanKey.startsWith('_')) return;
            if (parameterDecls.has(key)) return;

            // Suppress warnings for declarations on dead code lines
            if (deadLines.has(range.start.line)) return;

            // Module-level names are the file's public API — other
            // files import them via `from .this use { X }`. Skip the
            // unused-warning for anything that ended up in the file-
            // globals set (Pass 1 gates on brace-depth == 0). This is
            // the same rationale as not flagging a `define` as unused
            // when no in-file caller consumes it.
            if (fileGlobals.has(cleanKey)) return;

            const diagnostic = new vscode.Diagnostic(
                range,
                catchDecls.has(key)
                    ? `'${cleanKey}' is declared but never used — write \`catch (Type)\` when you don't need the exception.`
                    : `'${cleanKey}' is declared but never used.`,
                vscode.DiagnosticSeverity.Warning
            );

            diagnostic.tags = [vscode.DiagnosticTag.Unnecessary];
            diagnostic.code = "unused_symbol";

            diagnostics.push(diagnostic);
        }
    });

    // The compiler's own diagnostic wins on a line it reported (one
    // "undefined variable" squiggle, not a compiler error plus a lint).
    const compilerLines = compilerReportedLines(doc.uri);
    quirkDiagnostics.set(doc.uri, compilerLines
        ? diagnostics.filter(d => !compilerLines.has(d.range.start.line))
        : diagnostics);
}

export function subscribeToDocumentChanges(context: vscode.ExtensionContext, quirkDiagnostics: vscode.DiagnosticCollection): void {
    if (vscode.window.activeTextEditor) {
        refreshDiagnostics(vscode.window.activeTextEditor.document, quirkDiagnostics);
    }

    context.subscriptions.push(
        vscode.window.onDidChangeActiveTextEditor(editor => {
            if (editor) refreshDiagnostics(editor.document, quirkDiagnostics);
        })
    );

    let debounceTimer: ReturnType<typeof setTimeout> | undefined;
    context.subscriptions.push(
        vscode.workspace.onDidChangeTextDocument(e => {
            if (debounceTimer) clearTimeout(debounceTimer);
            debounceTimer = setTimeout(() => refreshDiagnostics(e.document, quirkDiagnostics), 300);
        })
    );

    context.subscriptions.push(
        vscode.workspace.onDidCloseTextDocument(doc => quirkDiagnostics.delete(doc.uri))
    );
}