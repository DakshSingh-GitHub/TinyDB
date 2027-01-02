#include "tdb/index/fts_index.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <unordered_set>

namespace tdb::index {

namespace {

bool is_stop_word_impl(std::string_view w) noexcept
{
    static const std::unordered_set<std::string_view> kStopWords = {
        "a",     "an",    "and",   "are",   "as",    "at",    "be",    "been",
        "being", "but",   "by",    "can",   "did",   "do",    "does",  "for",
        "from",  "had",   "has",   "have",  "he",    "her",   "his",   "how",
        "if",    "in",    "into",  "is",    "it",    "its",   "may",   "no",
        "not",   "of",    "on",    "or",    "our",   "out",   "she",   "so",
        "than",  "that",  "the",   "their", "them",  "then",  "there", "these",
        "they",  "this",  "those", "to",    "up",    "was",   "we",    "were",
        "what",  "when",  "where", "which", "who",   "will",  "with",  "would",
        "you",   "your",
    };
    return kStopWords.contains(w);
}

bool ends_with(std::string_view s, std::string_view suffix) noexcept
{
    return s.size() >= suffix.size() &&
           s.substr(s.size() - suffix.size()) == suffix;
}

bool is_consonant(std::string_view s, std::size_t idx) noexcept
{
    if (idx >= s.size()) return false;
    const char c = s[idx];
    return c != 'a' && c != 'e' && c != 'i' && c != 'o' && c != 'u';
}

std::string next_prefix_string(std::string_view prefix)
{
    std::string upper(prefix);
    while (!upper.empty()) {
        const auto uc = static_cast<unsigned char>(upper.back());
        if (uc < 0xffu) {
            upper.back() = static_cast<char>(uc + 1u);
            return upper;
        }
        upper.pop_back();
    }
    return {};
}

bool contains_phrase(const std::vector<std::string>& doc_tokens, std::string_view phrase)
{
    const auto p_tokens = FtsIndex::tokenize(phrase);
    if (p_tokens.empty() || p_tokens.size() > doc_tokens.size()) {
        return false;
    }
    const std::size_t limit = doc_tokens.size() - p_tokens.size();
    for (std::size_t i = 0; i <= limit; ++i) {
        bool match = true;
        for (std::size_t j = 0; j < p_tokens.size(); ++j) {
            if (doc_tokens[i + j] != p_tokens[j]) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

std::string to_lower_word(std::string_view sv)
{
    std::string out;
    out.reserve(sv.size());
    for (char ch : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

} // namespace

std::vector<std::string> FtsIndex::tokenize(std::string_view text)
{
    std::vector<std::string> tokens;
    std::string cur;
    for (char ch : text) {
        const auto uc = static_cast<unsigned char>(ch);
        if (std::isalnum(uc) != 0) {
            cur.push_back(static_cast<char>(std::tolower(uc)));
        } else if (!cur.empty()) {
            tokens.push_back(std::move(cur));
            cur.clear();
        }
    }
    if (!cur.empty()) {
        tokens.push_back(std::move(cur));
    }
    return tokens;
}

bool FtsIndex::is_stop_word(std::string_view token) noexcept
{
    return is_stop_word_impl(token);
}

std::string FtsIndex::stem(std::string_view token)
{
    std::string s = to_lower_word(token);
    if (s.size() < 4) {
        return s;
    }

    // Step 1: Plurals
    if (ends_with(s, "sses")) {
        s.resize(s.size() - 2);
    } else if (ends_with(s, "ies") && s.size() > 4) {
        s.resize(s.size() - 3);
        s.push_back('y');
    } else if (ends_with(s, "s") && !ends_with(s, "ss") && !ends_with(s, "us") &&
               !ends_with(s, "is")) {
        s.pop_back();
    }

    // Step 2: Progressive / past tense (-ing, -ed)
    if (ends_with(s, "ing") && s.size() >= 6) {
        s.resize(s.size() - 3);
        if (s.size() >= 2 && s.back() == s[s.size() - 2] && is_consonant(s, s.size() - 1) &&
            s.back() != 'l' && s.back() != 's' && s.back() != 'z') {
            s.pop_back();
        }
    } else if (ends_with(s, "ed") && s.size() >= 5) {
        s.resize(s.size() - 2);
        if (s.size() >= 2 && s.back() == s[s.size() - 2] && is_consonant(s, s.size() - 1) &&
            s.back() != 'l' && s.back() != 's' && s.back() != 'z') {
            s.pop_back();
        }
    }

    // Step 3: Common derivational suffixes
    if (ends_with(s, "tion") && s.size() >= 6) {
        s.resize(s.size() - 3); // -> -t
    } else if (ends_with(s, "ment") && s.size() >= 7) {
        s.resize(s.size() - 4);
    } else if (ends_with(s, "ness") && s.size() >= 7) {
        s.resize(s.size() - 4);
    } else if (ends_with(s, "ly") && s.size() >= 5) {
        s.resize(s.size() - 2);
    }

    return s;
}

std::vector<std::string> FtsIndex::analyze_tokens(std::string_view text)
{
    auto raw = tokenize(text);
    std::vector<std::string> out;
    out.reserve(raw.size());
    for (const auto& tok : raw) {
        if (!is_stop_word_impl(tok)) {
            out.push_back(stem(tok));
        }
    }
    if (out.empty() && !raw.empty()) {
        for (auto& tok : raw) {
            out.push_back(stem(tok));
        }
    }
    return out;
}

std::vector<std::string> FtsIndex::unique_terms(std::string_view text)
{
    auto all = analyze_tokens(text);
    std::unordered_set<std::string> seen;
    std::vector<std::string> out;
    out.reserve(all.size());
    for (auto& tok : all) {
        if (seen.insert(tok).second) {
            out.push_back(std::move(tok));
        }
    }
    return out;
}

FtsQuery FtsIndex::parse_query(std::string_view query_text)
{
    FtsQuery q;
    std::unordered_set<std::string> seen_terms;
    std::unordered_set<std::string> seen_prefixes;
    std::unordered_set<std::string> seen_excl;

    auto add_term = [&](std::string s) {
        if (!s.empty() && seen_terms.insert(s).second) {
            q.terms.push_back(std::move(s));
        }
    };
    auto add_prefix = [&](std::string s) {
        if (!s.empty() && seen_prefixes.insert(s).second) {
            q.prefixes.push_back(std::move(s));
        }
    };
    auto add_excl = [&](std::string s) {
        if (!s.empty() && seen_excl.insert(s).second) {
            q.excluded.push_back(std::move(s));
        }
    };

    const std::size_t n = query_text.size();
    std::size_t i = 0;
    bool pending_not = false;

    while (i < n) {
        while (i < n && std::isspace(static_cast<unsigned char>(query_text[i])) != 0) {
            ++i;
        }
        if (i >= n) break;

        // Quoted exact phrase: "..."
        if (query_text[i] == '"') {
            ++i;
            const std::size_t start = i;
            while (i < n && query_text[i] != '"') {
                ++i;
            }
            const std::string_view phrase_raw = query_text.substr(start, i - start);
            if (i < n && query_text[i] == '"') {
                ++i;
            }
            const auto ptoks = tokenize(phrase_raw);
            if (!ptoks.empty()) {
                std::string joined;
                for (std::size_t k = 0; k < ptoks.size(); ++k) {
                    if (k > 0) joined.push_back(' ');
                    joined += ptoks[k];
                    if (!is_stop_word_impl(ptoks[k])) {
                        add_term(stem(ptoks[k]));
                    }
                }
                q.phrases.push_back(std::move(joined));
            }
            pending_not = false;
            continue;
        }

        // Optional leading '-' negation marker
        bool negated = pending_not;
        pending_not = false;
        if (query_text[i] == '-' && i + 1 < n &&
            std::isalnum(static_cast<unsigned char>(query_text[i + 1])) != 0) {
            negated = true;
            ++i;
        }

        const std::size_t start = i;
        while (i < n && std::isalnum(static_cast<unsigned char>(query_text[i])) != 0) {
            ++i;
        }
        if (i == start) {
            ++i; // skip punctuation
            continue;
        }
        std::string word = to_lower_word(query_text.substr(start, i - start));
        bool is_prefix = false;
        if (i < n && query_text[i] == '*') {
            is_prefix = true;
            ++i;
        }

        if (!negated && !is_prefix && word == "not") {
            pending_not = true;
            continue;
        }
        if (!negated && !is_prefix && (word == "and" || word == "or")) {
            continue;
        }

        if (negated) {
            add_excl(stem(word));
        } else if (is_prefix && word.size() >= 2) {
            add_prefix(std::move(word));
        } else if (!is_stop_word_impl(word)) {
            add_term(stem(word));
        }
    }

    // Fallback when a query consists solely of stop words (e.g. "to be").
    if (q.terms.empty() && q.prefixes.empty() && q.phrases.empty() && q.excluded.empty()) {
        for (const auto& t : tokenize(query_text)) {
            add_term(stem(t));
        }
    }
    return q;
}

Result<void> FtsIndex::index_document(BPlusTree& tree, std::string_view text, RID rid,
                                      transaction::Transaction* txn)
{
    const auto terms = unique_terms(text);
    for (const auto& term : terms) {
        if (auto r = tree.insert(Value{term}, rid, txn); !r) {
            if (r.error().code == ErrorCode::DuplicateKey) {
                continue;
            }
            return r;
        }
    }
    return {};
}

Result<void> FtsIndex::remove_document(BPlusTree& tree, std::string_view text, RID rid,
                                       transaction::Transaction* txn)
{
    const auto terms = unique_terms(text);
    for (const auto& term : terms) {
        if (auto r = tree.remove(Value{term}, rid, txn); !r) {
            if (r.error().code == ErrorCode::KeyNotFound) {
                continue;
            }
            return std::unexpected(r.error());
        }
    }
    return {};
}

Result<std::size_t> FtsIndex::doc_frequency(BPlusTree& tree, std::string_view term)
{
    const std::string normalized = stem(term);
    const Value key{normalized};
    auto iter = tree.range_scan(key, key, true, true);
    std::size_t count = 0;
    while (true) {
        auto e = iter.next();
        if (!e) return std::unexpected(e.error());
        if (!e->has_value()) break;
        ++count;
    }
    return count;
}

Result<std::size_t> FtsIndex::prefix_doc_frequency(BPlusTree& tree, std::string_view prefix)
{
    const std::string low = to_lower_word(prefix);
    if (low.empty()) {
        return std::size_t{0};
    }
    const std::string high = next_prefix_string(low);
    const bool has_high = !high.empty();
    auto iter = has_high ? tree.range_scan(Value{low}, Value{high}, true, false)
                         : tree.range_scan(Value{low}, Value{std::monostate{}}, true, false);
    std::unordered_set<uint64_t> unique_rids;
    while (true) {
        auto e = iter.next();
        if (!e) return std::unexpected(e.error());
        if (!e->has_value()) break;
        const RID rid = (**e).rid;
        const uint64_t packed =
            (static_cast<uint64_t>(rid.page_id) << 32) | static_cast<uint64_t>(rid.slot_id);
        unique_rids.insert(packed);
    }
    return unique_rids.size();
}

double FtsIndex::compute_bm25(std::string_view doc_text, std::string_view query_text,
                              std::size_t total_docs, double avg_doc_len,
                              const std::unordered_map<std::string, std::size_t>& df_map)
{
    const FtsQuery fq = parse_query(query_text);
    if (fq.terms.empty() && fq.prefixes.empty() && fq.phrases.empty()) {
        return 0.0;
    }

    const auto raw_tokens = tokenize(doc_text);
    if (raw_tokens.empty()) {
        return 0.0;
    }
    const auto analyzed = analyze_tokens(doc_text);

    // 1. Check exclusions (-term / NOT term)
    if (!fq.excluded.empty()) {
        for (const auto& ex : fq.excluded) {
            for (const auto& tok : analyzed) {
                if (tok == ex) {
                    return 0.0;
                }
            }
        }
    }

    // 2. Check exact phrases ("a b")
    for (const auto& ph : fq.phrases) {
        if (!contains_phrase(raw_tokens, ph)) {
            return 0.0;
        }
    }

    std::unordered_map<std::string, std::size_t> tf;
    for (const auto& tok : analyzed) {
        tf[tok]++;
    }

    static constexpr double kK1 = 1.2;
    static constexpr double kB = 0.75;
    const double n_docs = static_cast<double>(std::max<std::size_t>(total_docs, 1));
    const double dl = static_cast<double>(analyzed.size());
    const double avgdl = (avg_doc_len > 0.0) ? avg_doc_len : std::max(dl, 1.0);

    double score = 0.0;
    auto add_bm25_term = [&](std::size_t freq, const std::string& df_key) {
        if (freq == 0) return;
        const double f = static_cast<double>(freq);
        std::size_t df_val = 1;
        if (auto dfit = df_map.find(df_key); dfit != df_map.end()) {
            df_val = std::clamp<std::size_t>(dfit->second, 1, std::max<std::size_t>(total_docs, 1));
        }
        const double df = static_cast<double>(df_val);
        const double idf = std::log(((n_docs - df + 0.5) / (df + 0.5)) + 1.0);
        const double denom = f + kK1 * (1.0 - kB + kB * (dl / avgdl));
        score += idf * ((f * (kK1 + 1.0)) / denom);
    };

    for (const auto& qt : fq.terms) {
        auto tfit = tf.find(qt);
        if (tfit != tf.end()) {
            add_bm25_term(tfit->second, qt);
        }
    }
    for (const auto& pref : fq.prefixes) {
        std::size_t p_freq = 0;
        for (const auto& tok : raw_tokens) {
            if (tok.starts_with(pref)) {
                ++p_freq;
            }
        }
        add_bm25_term(p_freq, pref + "*");
    }
    return score;
}

} // namespace tdb::index
