#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "tdb/common/status.hpp"
#include "tdb/common/types.hpp"
#include "tdb/index/bplus_tree.hpp"
#include "tdb/transaction/transaction_manager.hpp"

namespace tdb::index {

struct FtsQuery {
    std::vector<std::string> terms;    // stemmed positive terms
    std::vector<std::string> prefixes; // lowercase prefix strings (from `term*`)
    std::vector<std::string> phrases;  // normalized space-joined phrases (from `"exact phrase"`)
    std::vector<std::string> excluded; // stemmed excluded terms (from `-term` or `NOT term`)
};

class FtsIndex {
public:
    // Tokenizes text into ASCII lowercase alphanumeric tokens (no stop-word or stemming filter).
    [[nodiscard]] static std::vector<std::string> tokenize(std::string_view text);

    // Returns true if token is a common English stop word.
    [[nodiscard]] static bool is_stop_word(std::string_view token) noexcept;

    // Lightweight deterministic Porter-lite English stemmer (tokens of length >= 4 only).
    [[nodiscard]] static std::string stem(std::string_view token);

    // Tokenizes, removes stop words, and stems terms (falls back to raw tokens if all stop words).
    [[nodiscard]] static std::vector<std::string> analyze_tokens(std::string_view text);

    // Deduplicated analyzed terms for inverted-index storage.
    [[nodiscard]] static std::vector<std::string> unique_terms(std::string_view text);

    // Parses an FTS5-lite query supporting "phrases", prefix*, -term, and NOT term.
    [[nodiscard]] static FtsQuery parse_query(std::string_view query_text);

    // Inserts (term, rid) entries into the backing non-unique VARCHAR B+Tree.
    [[nodiscard]] static Result<void> index_document(BPlusTree& tree, std::string_view text,
                                                     RID rid,
                                                     transaction::Transaction* txn = nullptr);

    // Removes (term, rid) entries from the backing non-unique VARCHAR B+Tree.
    [[nodiscard]] static Result<void> remove_document(BPlusTree& tree, std::string_view text,
                                                      RID rid,
                                                      transaction::Transaction* txn = nullptr);

    // Counts postings in the backing B+Tree for a single analyzed term.
    [[nodiscard]] static Result<std::size_t> doc_frequency(BPlusTree& tree, std::string_view term);

    // Counts unique documents matching any term beginning with prefix (range scan [prefix, next)).
    [[nodiscard]] static Result<std::size_t> prefix_doc_frequency(BPlusTree& tree,
                                                                  std::string_view prefix);

    // Computes BM25 relevance score (Lucene positive-IDF variant: k1 = 1.2, b = 0.75).
    // Returns 0.0 if an excluded term matches, a required phrase is absent, or no positive term
    // or prefix matches the document.
    [[nodiscard]] static double compute_bm25(
        std::string_view doc_text, std::string_view query_text, std::size_t total_docs,
        double avg_doc_len, const std::unordered_map<std::string, std::size_t>& df_map);
};

} // namespace tdb::index
