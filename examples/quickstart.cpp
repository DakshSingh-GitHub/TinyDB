#include <filesystem>
#include <iostream>

#include "tinydb/database.hpp"

int main()
{
    const auto db_path = std::filesystem::temp_directory_path() / "tinydb_quickstart.db";
    std::filesystem::remove(db_path);
    std::filesystem::remove(std::filesystem::path(db_path.string() + ".wal"));

    auto db_res = tinydb::Database::open(db_path);
    if (!db_res) {
        std::cerr << "Failed to open TinyDB: " << db_res.error().message << "\n";
        return 1;
    }
    auto& db = **db_res;

    auto must_exec = [&](std::string_view sql) {
        auto res = db.execute(sql);
        if (!res) {
            std::cerr << "SQL error: " << res.error().message << "\n";
            std::exit(1);
        }
        return *res;
    };

    must_exec("CREATE TABLE books (id INT PRIMARY KEY, title VARCHAR(128) NOT NULL, price DOUBLE);");
    must_exec("CREATE INDEX idx_price ON books (price);");
    must_exec(
        "INSERT INTO books VALUES "
        "(1, 'Database Internals', 49.99), "
        "(2, 'Designing Data-Intensive Applications', 44.50), "
        "(3, 'Crafting Interpreters', 39.00);");

    // Demonstrate ACID rollback
    must_exec("BEGIN;");
    must_exec("UPDATE books SET price = 0.0 WHERE id = 1;");
    must_exec("ROLLBACK;");

    auto result = must_exec(
        "SELECT id, title, price FROM books WHERE price >= 40.0 ORDER BY price DESC;");
    std::cout << "Books priced >= $40.00 (index scan: " << (result.used_index ? "yes" : "no")
              << "):\n";
    for (const auto& row : result.rows) {
        std::cout << "  [" << tinydb::value_to_string(row[0]) << "] "
                  << tinydb::value_to_string(row[1]) << " - $"
                  << tinydb::value_to_string(row[2]) << "\n";
    }

    db_res->reset();
    std::filesystem::remove(db_path);
    std::filesystem::remove(std::filesystem::path(db_path.string() + ".wal"));
    return 0;
}
