// src/dxil/ps_sanitize.cpp — Port C++ de refs/mesh-hybrid-rs/crates/mh-dxil/
// src/ps_sanitize.rs (v0.10.9 Bloque 1, Causa raiz A: PS con SV_Barycentrics
// declarado pero no usado). Contenedor DXBC + parser/regex-free metadata LLVM
// 3.7 + pipeline opcional DXC COM. Todo error se reporta sin lanzar.
#include "ps_sanitize.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "dxc_com.h"

namespace mh::dxil {
namespace {

struct PsError : std::runtime_error {
    explicit PsError(const std::string& msg) : std::runtime_error(msg) {}
};

std::string TrimLeft(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    return s.substr(a);
}

std::string TrimRight(const std::string& s) {
    size_t b = s.size();
    while (b > 0 && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(0, b);
}

std::string Trim(const std::string& s) {
    return TrimLeft(TrimRight(s));
}

bool StartsWith(const std::string& s, const std::string& prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

bool EndsWith(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool EqualsIgnoreCaseAscii(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return true;
}

// Parseo decimal i64 equivalente a str::parse::<i64> (admite +/- y rechaza
// cualquier resto). Devuelve false sin lanzar.
bool ParseI64(const std::string& raw, long long& out) {
    const std::string t = Trim(raw);
    if (t.empty()) return false;
    const char* first = t.data();
    const char* last = t.data() + t.size();
    if (*first == '+') {
        ++first;
        if (first == last) return false;
    }
    long long v = 0;
    const auto res = std::from_chars(first, last, v, 10);
    if (res.ec != std::errc() || res.ptr != last) return false;
    out = v;
    return true;
}

long long ParseIntReq(const std::string& item) {
    // int_val: ultimo token separado por espacio/tab (trim previo).
    const std::string t = Trim(item);
    const size_t sp = t.find_last_of(" \t");
    const std::string tok = (sp == std::string::npos) ? t : t.substr(sp + 1);
    if (tok.empty()) throw PsError("int_val: token vacio");
    long long v = 0;
    if (!ParseI64(tok, v)) throw PsError("int_val: token invalido: " + tok);
    return v;
}

std::string Join(const std::vector<std::string>& v, const std::string& sep) {
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) out += sep;
        out += v[i];
    }
    return out;
}

// ---------------------------------------------------------------------------
// IrModule minimo (mismas reglas que ir.rs / llvm_ir.cpp Module)
// ---------------------------------------------------------------------------
struct PsModule {
    std::vector<std::string> lines;
    std::map<long long, std::string> md;
    long long next_md = 0;

    explicit PsModule(const std::string& text) {
        size_t pos = 0;
        while (true) {
            const size_t nl = text.find('\n', pos);
            if (nl == std::string::npos) {
                lines.push_back(text.substr(pos));
                break;
            }
            lines.push_back(text.substr(pos, nl - pos));
            pos = nl + 1;
        }
        for (const std::string& ln : lines) {
            long long id = 0;
            std::string body;
            if (ParseMdDefLine(ln, id, body)) md[id] = body;
        }
        next_md = md.empty() ? 0 : (md.rbegin()->first + 1);
    }

    static bool ParseMdDefLine(const std::string& line, long long& id, std::string& body) {
        if (line.empty() || line[0] != '!') return false;
        size_t i = 1;
        while (i < line.size() && line[i] >= '0' && line[i] <= '9') ++i;
        if (i == 1) return false;
        if (line.compare(i, 3, " = ") != 0) return false;
        if (!ParseI64(line.substr(1, i - 1), id)) return false;
        body = line.substr(i + 3);
        if (!body.empty() && body.back() == '\r') body.pop_back();
        return true;
    }

    std::optional<std::string> named_md(const std::string& name) const {
        const std::string prefix = "!" + name + " = !{";
        for (const std::string& raw : lines) {
            const std::string ln = TrimRight(raw);
            if (ln.size() > prefix.size() && StartsWith(ln, prefix) && EndsWith(ln, "}"))
                return ln.substr(prefix.size(), ln.size() - prefix.size() - 1);
        }
        return std::nullopt;
    }

    const std::string& md_at(long long i) const {
        auto it = md.find(i);
        if (it == md.end()) throw PsError("metadata !" + std::to_string(i) + " not found");
        return it->second;
    }

    void set_md(long long i, const std::string& body) {
        md[i] = body;
        const std::string prefix = "!" + std::to_string(i) + " = ";
        for (std::string& ln : lines) {
            if (StartsWith(ln, prefix)) {
                ln = prefix + body;
                return;
            }
        }
        throw PsError("metadata !" + std::to_string(i) + " not found");
    }

    long long add_md(const std::string& body) {
        const long long i = next_md++;
        md[i] = body;
        lines.push_back("!" + std::to_string(i) + " = " + body);
        return i;
    }

    std::string to_text() const {
        std::string out;
        for (size_t i = 0; i < lines.size(); ++i) {
            if (i) out += '\n';
            out += lines[i];
        }
        return out;
    }
};

std::optional<long long> MdRef(const std::string& raw) {
    const std::string t = Trim(raw);
    if (t.empty() || t[0] != '!') return std::nullopt;
    if (t.size() == 1) return std::nullopt;
    for (size_t i = 1; i < t.size(); ++i)
        if (t[i] < '0' || t[i] > '9') return std::nullopt;
    long long v = 0;
    if (!ParseI64(t.substr(1), v)) return std::nullopt;
    return v;
}

std::optional<std::vector<std::string>> MdItems(const std::string& raw) {
    const std::string body = Trim(raw);
    if (body == "null") return std::nullopt;
    if (!(StartsWith(body, "!{") && EndsWith(body, "}") && body.size() >= 2))
        throw PsError("invalid metadata tuple: " + body.substr(0, 80));
    const std::string inner = body.substr(2, body.size() - 3);
    std::vector<std::string> items;
    int depth = 0;
    bool in_str = false;
    bool escaped = false;
    std::string cur;
    for (char ch : inner) {
        if (in_str) {
            cur.push_back(ch);
            if (escaped) {
                escaped = false;
            } else if (ch == '\\') {
                escaped = true;
            } else if (ch == '"') {
                in_str = false;
            }
            continue;
        }
        if (ch == '"') {
            in_str = true;
            cur.push_back(ch);
        } else if (ch == '{' || ch == '[' || ch == '(' || ch == '<') {
            ++depth;
            cur.push_back(ch);
        } else if (ch == '}' || ch == ']' || ch == ')' || ch == '>') {
            --depth;
            cur.push_back(ch);
        } else if (ch == ',' && depth == 0) {
            items.push_back(Trim(cur));
            cur.clear();
        } else {
            cur.push_back(ch);
        }
    }
    const std::string tail = Trim(cur);
    if (!tail.empty()) items.push_back(tail);
    return items;
}

struct EntryInfo {
    long long eid = 0;
    std::vector<std::string> eitems;
    std::vector<std::string> sig;
};

EntryInfo EntryInfoOf(const PsModule& m) {
    auto ep_opt = m.named_md("dx.entryPoints");
    if (!ep_opt) throw PsError("dx.entryPoints metadata not found");
    auto ep = MdItems("!{" + *ep_opt + "}");
    if (!ep || ep->empty()) throw PsError("invalid dx.entryPoints");
    auto eid = MdRef((*ep)[0]);
    if (!eid) throw PsError("invalid dx.entryPoints reference");
    auto items_opt = MdItems(m.md_at(*eid));
    if (!items_opt) throw PsError("invalid dx.entryPoints tuple");
    if (items_opt->size() < 5) throw PsError("incomplete dx.entryPoints entry");
    std::vector<std::string> sig;
    auto sig_ref = MdRef((*items_opt)[2]);
    if (sig_ref) {
        auto s = MdItems(m.md_at(*sig_ref));
        if (s)
            sig = *s;
        else
            sig.assign(3, "null");
    } else {
        sig.assign(3, "null");
    }
    while (sig.size() < 3) sig.push_back("null");
    EntryInfo ei;
    ei.eid = *eid;
    ei.eitems = std::move(*items_opt);
    ei.sig = std::move(sig);
    return ei;
}

struct SigElem {
    long long id = 0;
    std::string name;
};

std::string SigNameFromItem(const std::string& item) {
    if (!(StartsWith(item, "!\"") && EndsWith(item, "\"") && item.size() >= 3))
        throw PsError("invalid signature name: " + item);
    return item.substr(2, item.size() - 3);
}

std::vector<SigElem> ParseSigElements(const PsModule& m, std::optional<long long> list_ref) {
    std::vector<SigElem> elems;
    if (!list_ref) return elems;
    auto list_opt = MdItems(m.md_at(*list_ref));
    if (!list_opt) return elems;
    for (const std::string& r : *list_opt) {
        auto rr = MdRef(r);
        if (!rr) continue;
        auto it_opt = MdItems(m.md_at(*rr));
        if (!it_opt) continue;
        const std::vector<std::string>& it = *it_opt;
        if (it.size() < 10) throw PsError("incomplete signature element metadata");
        SigElem e;
        e.name = SigNameFromItem(it[1]);
        e.id = ParseIntReq(it[0]);
        (void)ParseIntReq(it[2]);
        (void)ParseIntReq(it[3]);
        auto sr = MdRef(it[4]);
        if (sr) {
            auto sem = MdItems(m.md_at(*sr));
            if (sem)
                for (const std::string& x : *sem) (void)ParseIntReq(x);
        }
        (void)ParseIntReq(it[5]);
        (void)ParseIntReq(it[6]);
        (void)ParseIntReq(it[7]);
        (void)ParseIntReq(it[8]);
        (void)ParseIntReq(it[9]);
        elems.push_back(std::move(e));
    }
    return elems;
}

// Extrae el nombre de semantic de un elemento `!{i32 id, !"NAME", ...}`.
std::optional<std::string> ElementName(const std::vector<std::string>& items) {
    if (items.size() < 2) return std::nullopt;
    const std::string raw = Trim(items[1]);
    if (!StartsWith(raw, "!")) return std::nullopt;
    const std::string rest = TrimLeft(raw.substr(1));
    if (!StartsWith(rest, "\"") || !EndsWith(rest, "\"") || rest.size() < 2) return std::nullopt;
    return rest.substr(1, rest.size() - 2);
}

// v0.10.10: referencias literales a input-signature ids en loadInput/eval*.
struct InputSigRef {
    size_t start = 0;
    size_t end = 0;
    long long id = 0;
};

bool IsIntegerLiteralText(const std::string& s) {
    const std::string t = Trim(s);
    if (t.empty()) return false;
    size_t i = 0;
    if (t[0] == '-' || t[0] == '+') i = 1;
    if (i >= t.size()) return false;
    for (; i < t.size(); ++i)
        if (t[i] < '0' || t[i] > '9') return false;
    return true;
}

// Rangos (start, end) de argumentos top-level entre `open` y `close`.
std::vector<std::pair<size_t, size_t>> SplitCallArgs(const std::string& code, size_t open,
                                                     size_t close) {
    std::vector<std::pair<size_t, size_t>> ranges;
    int depth = 0;
    size_t start = open + 1;
    const size_t base = open + 1;
    for (size_t i = base; i < close; ++i) {
        const char ch = code[i];
        if (ch == '(' || ch == '[' || ch == '{' || ch == '<') {
            ++depth;
        } else if (ch == ')' || ch == ']' || ch == '}' || ch == '>') {
            --depth;
        } else if (ch == ',' && depth == 0) {
            ranges.push_back({start, i});
            start = i + 1;
        }
    }
    ranges.push_back({start, close});
    return ranges;
}

constexpr const char* kInputSigOps[4] = {
    "@dx.op.loadInput", "@dx.op.evalCentroid", "@dx.op.evalSampleIndex",
    "@dx.op.evalSnapped"};

bool MentionsInputSigOp(const std::string& code) {
    for (const char* needle : kInputSigOps)
        if (code.find(needle) != std::string::npos) return true;
    return false;
}

// Escanea loadInput/evalCentroid/evalSampleIndex/evalSnapped (id = 2o arg).
// Devuelve false si el id no se puede probar literal (fail-closed Used).
bool ScanInputSigRefs(const std::string& code, std::vector<InputSigRef>& refs) {
    for (const char* needle : kInputSigOps) {
        const size_t needleLen = std::char_traits<char>::length(needle);
        size_t pos = 0;
        while (true) {
            const size_t rel = code.find(needle, pos);
            if (rel == std::string::npos) break;
            const size_t at = rel;
            const size_t openRel = code.find('(', at + needleLen);
            if (openRel == std::string::npos) return false;
            const size_t open = openRel;
            int depth = 0;
            std::optional<size_t> close;
            for (size_t i = open; i < code.size(); ++i) {
                const char ch = code[i];
                if (ch == '(') {
                    ++depth;
                } else if (ch == ')') {
                    --depth;
                    if (depth == 0) {
                        close = i;
                        break;
                    }
                }
            }
            if (!close) return false;
            const auto args = SplitCallArgs(code, open, *close);
            if (args.size() < 2) return false;
            const size_t aStart = args[1].first;
            const size_t aEnd = args[1].second;
            const std::string arg = code.substr(aStart, aEnd - aStart);
            const std::string trimmed = Trim(arg);
            const size_t leading = arg.size() - TrimLeft(arg).size();
            const size_t trimmedStart = aStart + leading;
            if (!StartsWith(trimmed, "i32")) return false;
            const std::string rest = trimmed.substr(3);
            if (rest.empty() || !std::isspace(static_cast<unsigned char>(rest[0]))) return false;
            const std::string lit = TrimLeft(rest);
            if (lit.empty() || !IsIntegerLiteralText(lit)) return false;
            const size_t litOffset = trimmed.size() - lit.size();
            const size_t tokStart = trimmedStart + litOffset;
            const size_t tokEnd = tokStart + lit.size();
            long long id = 0;
            if (!ParseI64(lit, id)) return false;
            refs.push_back({tokStart, tokEnd, id});
            pos = *close + 1;
        }
    }
    std::sort(refs.begin(), refs.end(),
              [](const InputSigRef& a, const InputSigRef& b) { return a.start < b.start; });
    return true;
}

// True si `body` contiene una referencia metadata `!id` que no es prefijo/sufijo
// de un id `!<digits>` mas largo.
bool MdRefOccurs(const std::string& body, long long id) {
    const std::string pat = "!" + std::to_string(id);
    size_t pos = 0;
    while (true) {
        const size_t rel = body.find(pat, pos);
        if (rel == std::string::npos) break;
        const size_t start = rel;
        const size_t end = start + pat.size();
        const bool beforeOk =
            start == 0 || !std::isdigit(static_cast<unsigned char>(body[start - 1]));
        const bool afterOk =
            end >= body.size() || !std::isdigit(static_cast<unsigned char>(body[end]));
        if (beforeOk && afterOk) return true;
        pos = end;
    }
    return false;
}

// True si `node` es referenciado por otra metadata distinta de `list_ref`.
bool ReferencedOutside(const PsModule& m, long long node, long long list_ref) {
    for (const auto& [id, body] : m.md) {
        if (id == node || id == list_ref) continue;
        if (MdRefOccurs(body, node)) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// DXBC container (solo lectura SFI0, cotas estrictas como dxbc.rs)
// ---------------------------------------------------------------------------
uint32_t ReadU32Le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t ReadU64Le(const uint8_t* p) {
    return static_cast<uint64_t>(ReadU32Le(p)) | (static_cast<uint64_t>(ReadU32Le(p + 4)) << 32);
}

bool FindSfi0Part(const uint8_t* bytes, size_t len, const uint8_t*& out_data, size_t& out_len) {
    if (len < 32) return false;
    if (!(bytes[0] == 'D' && bytes[1] == 'X' && bytes[2] == 'B' && bytes[3] == 'C')) return false;
    const uint64_t total_size = ReadU32Le(bytes + 24);
    if (total_size < 32 || total_size > len) return false;
    const uint64_t part_count = ReadU32Le(bytes + 28);
    constexpr uint64_t kMaxParts = 64;
    if (part_count > kMaxParts) return false;
    const uint64_t table_end = 32ull + part_count * 4ull;
    if (table_end > total_size) return false;

    bool found = false;
    for (uint64_t i = 0; i < part_count; ++i) {
        const uint64_t off = ReadU32Le(bytes + 32 + i * 4);
        const uint64_t hdr_end = off + 8ull;
        if (hdr_end > total_size) return false;
        const uint32_t part_size = ReadU32Le(bytes + off + 4);
        const uint64_t data_end = hdr_end + static_cast<uint64_t>(part_size);
        if (data_end > total_size) return false;
        if (!found && bytes[off] == 'S' && bytes[off + 1] == 'F' && bytes[off + 2] == 'I' &&
            bytes[off + 3] == '0') {
            found = true;
            out_data = bytes + hdr_end;
            out_len = static_cast<size_t>(data_end - hdr_end);
        }
    }
    return found;
}

}  // namespace

bool DxbcRequiresBarycentrics(const std::vector<uint8_t>& dxbc) noexcept {
    try {
        const uint8_t* part = nullptr;
        size_t part_len = 0;
        if (!FindSfi0Part(dxbc.data(), dxbc.size(), part, part_len)) return false;
        if (part_len < 8) return false;
        const uint64_t flags = ReadU64Le(part);
        return (flags & kSfi0RequiresBarycentrics) != 0;
    } catch (...) {
        return false;
    }
}

PsBarycentricsLlResult SanitizePsBarycentricsLl(const std::string& ps_ll) noexcept {
    PsBarycentricsLlResult res;
    res.ll = ps_ll;
    res.status = PsBarycentricsStatus::NotBarycentric;
    try {
        PsModule m(ps_ll);
        EntryInfo ei = EntryInfoOf(m);
        const auto input_list_ref = MdRef(ei.sig[0]);
        const std::vector<SigElem> elems = ParseSigElements(m, input_list_ref);
        std::set<long long> bary_ids;
        for (const SigElem& e : elems)
            if (EqualsIgnoreCaseAscii(e.name, "SV_Barycentrics")) bary_ids.insert(e.id);
        if (bary_ids.empty()) {
            res.status = PsBarycentricsStatus::NotBarycentric;
            res.ok = true;
            return res;
        }

        // v0.10.10: valida la lista y construye el mapeo old_id -> new_id
        // reindexando 0..n-1 todos los elementos restantes antes de mutar.
        if (!input_list_ref) throw PsError("input signature list reference missing");
        auto list_items_opt = MdItems(m.md_at(*input_list_ref));
        if (!list_items_opt) throw PsError("input signature list is not a metadata tuple");
        struct ElemPlan {
            long long old_ref = 0;
            std::optional<std::string> new_body;
        };
        std::vector<ElemPlan> plan;
        plan.reserve(list_items_opt->size());
        std::set<long long> seen_ids;
        std::map<long long, long long> old_to_new;
        long long next_id = 0;
        for (const std::string& item : *list_items_opt) {
            auto old_ref = MdRef(item);
            if (!old_ref)
                throw PsError("signature element is not a metadata ref: " + item);
            const std::string& body = m.md_at(*old_ref);
            auto tuple_opt = MdItems(body);
            if (!tuple_opt)
                throw PsError("signature element !" + std::to_string(*old_ref) +
                              " is not a tuple");
            std::vector<std::string> tuple = *tuple_opt;
            if (tuple.empty())
                throw PsError("signature element !" + std::to_string(*old_ref) + " is empty");
            const long long old_id = ParseIntReq(tuple[0]);
            if (!seen_ids.insert(old_id).second)
                throw PsError("duplicate input signature id " + std::to_string(old_id));
            auto name = ElementName(tuple);
            if (!name)
                throw PsError("signature element !" + std::to_string(*old_ref) +
                              " has no semantic name");
            if (EqualsIgnoreCaseAscii(*name, "SV_Barycentrics")) continue;
            const long long new_id = next_id++;
            old_to_new[old_id] = new_id;
            std::optional<std::string> new_body;
            if (new_id != old_id) {
                tuple[0] = "i32 " + std::to_string(new_id);
                new_body = "!{" + Join(tuple, ", ") + "}";
            }
            plan.push_back({*old_ref, std::move(new_body)});
        }

        // Scan de uso: loadInput/eval* de un id barycentrics, id no
        // literal/desconocido, o attributeAtVertex -> Used. Recoge ediciones.
        struct LineEdits {
            size_t line = 0;
            std::vector<InputSigRef> edits;
        };
        std::vector<LineEdits> line_edits;
        for (size_t li = 0; li < m.lines.size(); ++li) {
            const std::string& raw = m.lines[li];
            const size_t semi = raw.find(';');
            const std::string code = (semi == std::string::npos) ? raw : raw.substr(0, semi);
            if (code.find("@dx.op.attributeAtVertex") != std::string::npos) {
                res.status = PsBarycentricsStatus::Used;
                res.ok = true;
                return res;
            }
            if (!MentionsInputSigOp(code)) continue;
            const std::string trimmed_code = TrimLeft(code);
            if (StartsWith(trimmed_code, "declare ") || StartsWith(trimmed_code, "declare\t"))
                continue;
            std::vector<InputSigRef> refs;
            if (!ScanInputSigRefs(code, refs)) {
                res.status = PsBarycentricsStatus::Used;
                res.ok = true;
                return res;
            }
            if (refs.empty()) {
                res.status = PsBarycentricsStatus::Used;
                res.ok = true;
                return res;
            }
            std::vector<InputSigRef> edits;
            for (const InputSigRef& r : refs) {
                if (bary_ids.count(r.id)) {
                    res.status = PsBarycentricsStatus::Used;
                    res.ok = true;
                    return res;
                }
                auto it = old_to_new.find(r.id);
                if (it == old_to_new.end()) {
                    res.status = PsBarycentricsStatus::Used;
                    res.ok = true;
                    return res;
                }
                if (it->second != r.id) {
                    InputSigRef e = r;
                    e.id = it->second;
                    edits.push_back(e);
                }
            }
            if (!edits.empty()) line_edits.push_back({li, std::move(edits)});
        }

        // Localiza el campo i64 de flags en las propiedades del entry point.
        auto props_ref = MdRef(ei.eitems[4]);
        if (!props_ref) throw PsError("shader properties metadata reference missing");
        auto props_opt = MdItems(m.md_at(*props_ref));
        if (!props_opt) throw PsError("shader properties metadata is not a tuple");
        std::vector<std::string> props = *props_opt;
        std::optional<size_t> flags_idx;
        size_t i = 0;
        while (i + 1 < props.size()) {
            const long long prop_ty = ParseIntReq(props[i]);
            if (prop_ty == 0) {
                if (!StartsWith(Trim(props[i + 1]), "i64 "))
                    throw PsError("shader flags property is not i64");
                flags_idx = i + 1;
                break;
            }
            i += 2;
        }
        if (!flags_idx) throw PsError("shader flags property (type 0) missing");
        const long long flags = ParseIntReq(props[*flags_idx]);
        const long long new_flags = flags & ~kShaderFlagBarycentrics;
        props[*flags_idx] = "i64 " + std::to_string(new_flags);

        // Validacion completa: muta lineas (edits de id de derecha a izquierda).
        for (LineEdits& le : line_edits) {
            std::sort(le.edits.begin(), le.edits.end(),
                      [](const InputSigRef& a, const InputSigRef& b) {
                          return a.start > b.start;
                      });
            std::string& line = m.lines[le.line];
            for (const InputSigRef& e : le.edits) {
                line.replace(e.start, e.end - e.start, std::to_string(e.id));
            }
        }
        std::set<long long> shared;
        for (const ElemPlan& e : plan) {
            if (e.new_body && ReferencedOutside(m, e.old_ref, *input_list_ref))
                shared.insert(e.old_ref);
        }
        std::vector<std::string> kept_refs;
        kept_refs.reserve(plan.size());
        for (const ElemPlan& e : plan) {
            std::string final_ref;
            if (e.new_body && shared.count(e.old_ref)) {
                // Copia metadata compartida (p.ej. con la firma de salida) en
                // lugar de mutar el nodo original en sitio.
                const long long new_ref = m.add_md(*e.new_body);
                final_ref = "!" + std::to_string(new_ref);
            } else if (e.new_body) {
                m.set_md(e.old_ref, *e.new_body);
                final_ref = "!" + std::to_string(e.old_ref);
            } else {
                final_ref = "!" + std::to_string(e.old_ref);
            }
            kept_refs.push_back(final_ref);
        }
        const std::string new_list_body = "!{" + Join(kept_refs, ", ") + "}";
        const std::string new_props_body = "!{" + Join(props, ", ") + "}";
        m.set_md(*input_list_ref, new_list_body);
        m.set_md(*props_ref, new_props_body);

        res.status = PsBarycentricsStatus::Sanitized;
        res.ll = m.to_text();
        res.ok = true;
        return res;
    } catch (const std::exception& e) {
        res.status = PsBarycentricsStatus::NotBarycentric;
        res.ok = false;
        res.err = e.what();
        return res;
    } catch (...) {
        res.status = PsBarycentricsStatus::NotBarycentric;
        res.ok = false;
        res.err = "exception sanitizing PS barycentrics";
        return res;
    }
}

PsBarycentricsResult SanitizePsBarycentrics(const std::vector<uint8_t>& dxbc) noexcept {
    PsBarycentricsResult out;
    out.bytes = dxbc;
    out.status = PsBarycentricsStatus::NotBarycentric;
    try {
        std::string ll;
        std::string err;
        const std::int32_t dhr = dxc::Disassemble(dxbc, &ll, &err);
        if (dhr != 0) {
            out.ok = false;
            out.bytes.clear();
            out.err = "PS disassemble failed: " + err;
            return out;
        }
        PsBarycentricsLlResult llres = SanitizePsBarycentricsLl(ll);
        out.status = llres.status;
        if (!llres.ok) {
            out.ok = false;
            out.bytes.clear();
            out.err = llres.err;
            return out;
        }
        if (llres.status != PsBarycentricsStatus::Sanitized) {
            out.ok = true;
            out.bytes = dxbc;
            return out;
        }
        std::vector<uint8_t> blob;
        const std::int32_t ahr = dxc::Assemble(llres.ll, &blob, &err);
        if (ahr != 0 || blob.empty()) {
            out.ok = false;
            out.bytes.clear();
            out.err = "PS assemble failed: " + err;
            return out;
        }
        out.ok = true;
        out.bytes = std::move(blob);
        return out;
    } catch (...) {
        out.ok = false;
        out.bytes.clear();
        out.err = "exception sanitizing PS barycentrics bytes";
        return out;
    }
}

}  // namespace mh::dxil
