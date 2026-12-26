#include "tinydb/index/fts_index.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <unordered_set>

namespace tinydb::index {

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

std::vector<std::string> FtsIndex::unique_terms(std::string_view text)
{
    auto all = tokenize(text);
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
    const Value key{std::string(term)};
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

double FtsIndex::compute_bm25(std::string_view doc_text, std::string_view query_text,
                              std::size_t total_docs, double avg_doc_len,
                              const std::unordered_map<std::string, std::size_t>& df_map)
{
    const auto query_terms = unique_terms(query_text);
    if (query_terms.empty()) {
        return 0.0;
    }
    const auto doc_tokens = tokenize(doc_text);
    if (doc_tokens.empty()) {
        return 0.0;
    }

    std::unordered_map<std::string, std::size_t> tf;
    for (const auto& tok : doc_tokens) {
        tf[tok]++;
    }

    static constexpr double kK1 = 1.2;
    static constexpr double kB = 0.75;
    const double n_docs = static_cast<double>(std::max<std::size_t>(total_docs, 1));
    const double dl = static_cast<double>(doc_tokens.size());
    const double avgdl = (avg_doc_len > 0.0) ? avg_doc_len : dl;

    double score = 0.0;
    for (const auto& qt : query_terms) {
        auto tfit = tf.find(qt);
        if (tfit == tf.end() || tfit->second == 0) {
            continue;
        }
        const double f = static_cast<double>(tfit->second);
        std::size_t df_val = 1;
        if (auto dfit = df_map.find(qt); dfit != df_map.end()) {
            df_val = std::max<std::size_t>(dfit->second, 1);
        }
        const double df = static_cast<double>(df_val);
        const double idf = std::log(((n_docs - df + 0.5) / (df + 0.5)) + 1.0);
        const double denom = f + kK1 * (1.0 - kB + kB * (dl / avgdl));
        score += idf * ((f * (kK1 + 1.0)) / denom);
    }
    return score;
}

} // namespace tinydb::index
