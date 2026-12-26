#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "tinydb/common/status.hpp"
#include "tinydb/common/types.hpp"
#include "tinydb/index/bplus_tree.hpp"
#include "tinydb/transaction/transaction_manager.hpp"

namespace tinydb::index {

class FtsIndex {
public:
    // Tokenizes text into ASCII lowercase alphanumeric terms.
    [[nodiscard]] static std::vector<std::string> tokenize(std::string_view text);

    // Tokenizes and deduplicates terms for inverted-index storage.
    [[nodiscard]] static std::vector<std::string> unique_terms(std::string_view text);

    // Inserts (term, rid) entries into the backing non-unique VARCHAR B+Tree.
    [[nodiscard]] static Result<void> index_document(BPlusTree& tree, std::string_view text,
                                                     RID rid,
                                                     transaction::Transaction* txn = nullptr);

    // Removes (term, rid) entries from the backing non-unique VARCHAR B+Tree.
    [[nodiscard]] static Result<void> remove_document(BPlusTree& tree, std::string_view text,
                                                      RID rid,
                                                      transaction::Transaction* txn = nullptr);

    // Counts postings in the backing B+Tree for a single lowercase term.
    [[nodiscard]] static Result<std::size_t> doc_frequency(BPlusTree& tree, std::string_view term);

    // Computes BM25 relevance score (Lucene positive-IDF variant: k1 = 1.2, b = 0.75).
    // Returns 0.0 when no query term matches the document.
    [[nodiscard]] static double compute_bm25(
        std::string_view doc_text, std::string_view query_text, std::size_t total_docs,
        double avg_doc_len, const std::unordered_map<std::string, std::size_t>& df_map);
};

} // namespace tinydb::index
