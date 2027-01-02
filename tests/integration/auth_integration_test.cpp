#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "tdb/database.hpp"

namespace tdb {
namespace {

class ScopedAuthAndDbDir {
public:
    explicit ScopedAuthAndDbDir(const std::string& name)
        : root_(std::filesystem::temp_directory_path() / name),
          auth_dir_(root_ / "auth"),
          db_path_(root_ / "test.db")
    {
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
        std::filesystem::create_directories(root_);
        ::setenv("TDB_AUTH_DIR", auth_dir_.c_str(), 1);
    }

    ~ScopedAuthAndDbDir()
    {
        ::unsetenv("TDB_AUTH_DIR");
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
    }

    const std::filesystem::path& root() const noexcept { return root_; }
    const std::filesystem::path& auth_dir() const noexcept { return auth_dir_; }
    const std::filesystem::path& db_path() const noexcept { return db_path_; }

private:
    std::filesystem::path root_;
    std::filesystem::path auth_dir_;
    std::filesystem::path db_path_;
};

TEST(AuthIntegration, RolesTableScopingAndSystemTableProtection)
{
    ScopedAuthAndDbDir env("tdb_auth_roles_test");
    ASSERT_TRUE(auth::create_master_user("tdbpass").has_value());

    auto db_res = Database::open(env.db_path());
    ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
    auto& db = *db_res;

    // Setup tables via tdb
    auto tdb_sess = db->create_session();
    ASSERT_TRUE(tdb_sess->authenticate("tdb", "tdbpass").has_value());
    EXPECT_EQ(tdb_sess->principal().role, UserRole::ParentSuperuser);

    ASSERT_TRUE(tdb_sess->execute("CREATE TABLE t1 (id INT PRIMARY KEY, v VARCHAR);").has_value());
    ASSERT_TRUE(tdb_sess->execute("CREATE TABLE t2 (id INT PRIMARY KEY, v VARCHAR);").has_value());
    ASSERT_TRUE(tdb_sess->execute("CREATE TABLE t3 (id INT PRIMARY KEY, v VARCHAR);").has_value());
    ASSERT_TRUE(tdb_sess->execute("INSERT INTO t1 VALUES (1, 'a');").has_value());
    ASSERT_TRUE(tdb_sess->execute("INSERT INTO t2 VALUES (1, 'b');").has_value());
    ASSERT_TRUE(tdb_sess->execute("INSERT INTO t3 VALUES (1, 'c');").has_value());

    // Create DB users
    ASSERT_TRUE(db->upsert_user(*tdb_sess, "alice_admin", "apass", UserRole::Admin).has_value());
    ASSERT_TRUE(db->upsert_user(*tdb_sess, "bob_viewer", "vpass", UserRole::Viewer).has_value());
    ASSERT_TRUE(
        db->upsert_user(*tdb_sess, "carol_viewer", "vpass2", UserRole::Viewer, {"T1", "t2"})
            .has_value());
    ASSERT_TRUE(db->upsert_user(*tdb_sess, "dave_editor", "epass", UserRole::Editor).has_value());
    ASSERT_TRUE(
        db->upsert_user(*tdb_sess, "eve_editor", "epass2", UserRole::Editor, {"t1", "t2"})
            .has_value());

    // Non-existent table in allowed_tables must be rejected
    auto missing_tbl =
        db->upsert_user(*tdb_sess, "ghost", "gpass", UserRole::Viewer, {"no_such_table"});
    ASSERT_FALSE(missing_tbl.has_value());
    EXPECT_EQ(missing_tbl.error().code, ErrorCode::SemanticError);

    auto alter_missing_tbl =
        db->alter_user(*tdb_sess, "eve_editor", "epass2", "role", "viewer", {"no_such_table"});
    ASSERT_FALSE(alter_missing_tbl.has_value());
    EXPECT_EQ(alter_missing_tbl.error().code, ErrorCode::SemanticError);

    // __tinydb_users must be hidden from list_tables() and table_schema()
    const auto tables = db->list_tables();
    for (const auto& t : tables) {
        EXPECT_NE(t, "__tinydb_users");
    }
    EXPECT_FALSE(db->table_schema("__tinydb_users").has_value());

    // Direct SQL access to __tinydb_users blocked even for tdb and admin
    auto direct_sel = tdb_sess->execute("SELECT * FROM __tinydb_users;");
    ASSERT_FALSE(direct_sel.has_value());
    EXPECT_EQ(direct_sel.error().code, ErrorCode::PermissionDenied);

    auto direct_drop = tdb_sess->execute("DROP TABLE __tinydb_users;");
    ASSERT_FALSE(direct_drop.has_value());
    EXPECT_EQ(direct_drop.error().code, ErrorCode::PermissionDenied);

    // Admin session checks
    auto admin_sess = db->create_session();
    ASSERT_TRUE(admin_sess->authenticate("alice_admin", "apass").has_value());
    EXPECT_TRUE(admin_sess->execute("SELECT * FROM t1;").has_value());
    EXPECT_TRUE(admin_sess->execute("VACUUM;").has_value());
    // Non-tdb admin cannot overwrite tdb
    auto overwrite_tdb = db->upsert_user(*admin_sess, "tdb", "hacked", UserRole::Admin);
    ASSERT_FALSE(overwrite_tdb.has_value());
    EXPECT_EQ(overwrite_tdb.error().code, ErrorCode::PermissionDenied);

    // Scoped Viewer (t1, t2)
    auto cv_sess = db->create_session();
    ASSERT_TRUE(cv_sess->authenticate("carol_viewer", "vpass2").has_value());
    EXPECT_TRUE(cv_sess->execute("SELECT * FROM t1;").has_value());
    EXPECT_TRUE(cv_sess->execute("SELECT * FROM t2;").has_value());
    EXPECT_TRUE(cv_sess->explain("SELECT * FROM t1;").has_value());

    auto cv_t3 = cv_sess->execute("SELECT * FROM t3;");
    ASSERT_FALSE(cv_t3.has_value());
    EXPECT_EQ(cv_t3.error().code, ErrorCode::PermissionDenied);

    auto cv_ins = cv_sess->execute("INSERT INTO t1 VALUES (2, 'x');");
    ASSERT_FALSE(cv_ins.has_value());
    EXPECT_EQ(cv_ins.error().code, ErrorCode::PermissionDenied);

    auto cv_ddl = cv_sess->execute("CREATE TABLE t4 (id INT PRIMARY KEY);");
    ASSERT_FALSE(cv_ddl.has_value());
    EXPECT_EQ(cv_ddl.error().code, ErrorCode::PermissionDenied);

    auto cv_vac = cv_sess->execute("VACUUM;");
    ASSERT_FALSE(cv_vac.has_value());
    EXPECT_EQ(cv_vac.error().code, ErrorCode::PermissionDenied);

    auto cv_explain_ins = cv_sess->explain("INSERT INTO t1 VALUES (2, 'x');");
    ASSERT_FALSE(cv_explain_ins.has_value());
    EXPECT_EQ(cv_explain_ins.error().code, ErrorCode::PermissionDenied);

    // Read-only TCL allowed, savepoint rejected for Viewer
    EXPECT_TRUE(cv_sess->execute("BEGIN;").has_value());
    auto cv_sp = cv_sess->execute("SAVEPOINT sp1;");
    ASSERT_FALSE(cv_sp.has_value());
    EXPECT_EQ(cv_sp.error().code, ErrorCode::PermissionDenied);
    EXPECT_TRUE(cv_sess->execute("ROLLBACK;").has_value());

    // Scoped Editor (t1, t2)
    auto ee_sess = db->create_session();
    ASSERT_TRUE(ee_sess->authenticate("eve_editor", "epass2").has_value());
    EXPECT_TRUE(ee_sess->execute("INSERT INTO t1 VALUES (2, 'x');").has_value());
    EXPECT_TRUE(ee_sess->execute("UPDATE t1 SET v = 'y' WHERE id = 2;").has_value());
    EXPECT_TRUE(ee_sess->execute("DELETE FROM t1 WHERE id = 2;").has_value());
    EXPECT_TRUE(ee_sess->execute("BEGIN;").has_value());
    EXPECT_TRUE(ee_sess->execute("SAVEPOINT sp1;").has_value());
    EXPECT_TRUE(ee_sess->execute("ROLLBACK TO SAVEPOINT sp1;").has_value());
    EXPECT_TRUE(ee_sess->execute("COMMIT;").has_value());

    auto ee_t3_ins = ee_sess->execute("INSERT INTO t3 VALUES (2, 'z');");
    ASSERT_FALSE(ee_t3_ins.has_value());
    EXPECT_EQ(ee_t3_ins.error().code, ErrorCode::PermissionDenied);

    auto ee_drop = ee_sess->execute("DROP TABLE t1;");
    ASSERT_FALSE(ee_drop.has_value());
    EXPECT_EQ(ee_drop.error().code, ErrorCode::PermissionDenied);

    auto ee_users = db->list_users(*ee_sess);
    ASSERT_FALSE(ee_users.has_value());
    EXPECT_EQ(ee_users.error().code, ErrorCode::PermissionDenied);

    // List users as admin returns usernames/roles/tables without hashes
    auto listed = db->list_users(*admin_sess);
    ASSERT_TRUE(listed.has_value());
    EXPECT_EQ(listed->size(), 5u);
}

TEST(AuthIntegration, UsersPersistAcrossReopenAndCrashRecovery)
{
    ScopedAuthAndDbDir env("tdb_auth_persist_test");
    ASSERT_TRUE(auth::create_master_user("tdbpass").has_value());

    {
        auto db_res = Database::open(env.db_path());
        ASSERT_TRUE(db_res.has_value());
        auto& db = *db_res;
        auto tdb_sess = db->create_session();
        ASSERT_TRUE(tdb_sess->authenticate("tdb", "tdbpass").has_value());
        ASSERT_TRUE(tdb_sess->execute("CREATE TABLE items (id INT PRIMARY KEY);").has_value());
        ASSERT_TRUE(
            db->upsert_user(*tdb_sess, "daksh", "daksh123", UserRole::Editor, {"items"})
                .has_value());
        // Simulate abrupt crash without destructor checkpoint
        db->simulate_crash();
    }

    // Reopen and verify WAL recovery restored __tdb_users and user account
    {
        auto db_res = Database::open(env.db_path());
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        auto& db = *db_res;
        auto tdb_sess = db->create_session();
        ASSERT_TRUE(tdb_sess->authenticate("tdb", "tdbpass").has_value());
        auto users = db->list_users(*tdb_sess);
        ASSERT_TRUE(users.has_value());
        ASSERT_EQ(users->size(), 1u);
        EXPECT_EQ((*users)[0].username, "daksh");

        auto sess = db->create_session();
        ASSERT_TRUE(sess->authenticate("daksh", "daksh123").has_value());
        EXPECT_EQ(sess->principal().role, UserRole::Editor);
        EXPECT_TRUE(sess->execute("INSERT INTO items VALUES (42);").has_value());
        EXPECT_FALSE(sess->execute("DROP TABLE items;").has_value());
    }
}

#if defined(TDB_CLI_PATH) && !defined(_WIN32)
TEST(AuthIntegration, CliFirstTimeSetupAndUserCommandsEndToEnd)
{
    ScopedAuthAndDbDir env("tdb_auth_cli_test");
    const std::filesystem::path cli(TDB_CLI_PATH);
    ASSERT_TRUE(std::filesystem::exists(cli));

    const std::filesystem::path script_in = env.root() / "setup_and_commands.txt";
    const std::filesystem::path out_log = env.root() / "cli_out.txt";
    {
        std::ofstream fout(script_in);
        // Empty password first (rejected), then valid password for tdb
        fout << "\n";
        fout << "master123\n";
        fout << "CREATE TABLE t1 (id INT PRIMARY KEY, name VARCHAR);\n";
        fout << "CREATE TABLE t2 (id INT PRIMARY KEY, name VARCHAR);\n";
        fout << "INSERT INTO t1 VALUES (1, 'one');\n";
        fout << "INSERT INTO t2 VALUES (2, 'two');\n";
        fout << "/create-user daksh daksh123 viewer {t1}\n";
        fout << "/user\n";
        fout << "/whoami\n";
        fout << "/switch-user daksh daksh123\n";
        fout << "/whoami\n";
        fout << "/user\n";
        fout << "/create-user hacker pass123 admin\n";
        fout << "/switch-user tdb master123\n";
        fout << "/alter-user daksh daksh123 role editor {t1, t2}\n";
        fout << "/alter-user daksh daksh123 viewer {t1}\n";
        fout << "/alter-user daksh daksh123 editor {t1, t2}\n";
        fout << "/alter-user daksh daksh123 password daksh_new\n";
        fout << "/alter-user daksh daksh_new username daksh2\n";
        fout << "/switch-user daksh2 daksh_new\n";
        fout << "/alter-user daksh2 daksh_new role admin\n";
        fout << "/create-user ghost gpass viewer {missing_tbl}\n";
        fout << "/switch-user tdb master123\n";
        fout << "/create-user ghost gpass viewer {missing_tbl}\n";
        fout << "/switch-user daksh2 daksh_new\n";
        fout << "/connect-local " << (env.root() / "other.db").string() << "\n";
        fout << "tdb\n";
        fout << "master123\n";
        fout << "/whoami\n";
        fout << ".exit\n";
    }

    const std::string cmd = "\"" + cli.string() + "\" --db \"" + env.db_path().string() +
                            "\" < \"" + script_in.string() + "\" > \"" + out_log.string() +
                            "\" 2>&1";
    const int rc = std::system(cmd.c_str());
    EXPECT_EQ(rc, 0);

    std::ifstream fin(out_log);
    std::ostringstream buf;
    buf << fin.rdbuf();
    const std::string output = buf.str();

    EXPECT_NE(output.find("set a password for tdb:"), std::string::npos);
    EXPECT_NE(output.find("tdb > password set"), std::string::npos);
    EXPECT_NE(output.find("tdb (test, tdb@tdb) >"), std::string::npos);
    EXPECT_NE(output.find("User 'daksh' saved with role viewer on {t1}."), std::string::npos);
    EXPECT_NE(output.find("Switched to user 'daksh' (viewer)."), std::string::npos);
    EXPECT_NE(output.find("tdb (test, daksh) >"), std::string::npos);
    EXPECT_NE(output.find("Error [PermissionDenied]: Listing users requires admin privileges"),
              std::string::npos);
    EXPECT_NE(output.find("Error [PermissionDenied]: User management requires admin privileges"),
              std::string::npos);
    EXPECT_NE(output.find("Switched to user 'tdb' (parent_superuser)."), std::string::npos);
    EXPECT_NE(output.find("Updated role for user 'daksh'."), std::string::npos);
    EXPECT_NE(output.find("Updated password for user 'daksh'."), std::string::npos);
    EXPECT_NE(output.find("Updated username for user 'daksh'."), std::string::npos);
    EXPECT_NE(output.find("Switched to user 'daksh2' (editor)."), std::string::npos);
    EXPECT_NE(output.find("tdb (test, daksh2) >"), std::string::npos);
    EXPECT_NE(output.find("Table does not exist: missing_tbl"), std::string::npos);
    EXPECT_NE(output.find("tdb (other, tdb@tdb) >"), std::string::npos);
    EXPECT_NE(output.find("daksh"), std::string::npos);
    EXPECT_NE(output.find("parent_superuser"), std::string::npos);
    EXPECT_TRUE(auth::master_user_exists());

    // Now test --user / --password --exec as renamed scoped editor daksh2
    const std::string ok_cmd = "\"" + cli.string() + "\" --db \"" + env.db_path().string() +
                               "\" --user daksh2 --password daksh_new --exec \"SELECT * FROM t1;\" > /dev/null 2>&1";
    EXPECT_EQ(std::system(ok_cmd.c_str()), 0);

    const std::string denied_cmd = "\"" + cli.string() + "\" --db \"" + env.db_path().string() +
                                   "\" --user daksh2 --password daksh_new --exec \"DROP TABLE t2;\" > /dev/null 2>&1";
    EXPECT_NE(std::system(denied_cmd.c_str()), 0);

    // Second CLI session on the same DB file sees persisted users via /user
    const std::filesystem::path script_in2 = env.root() / "second_session.txt";
    const std::filesystem::path out_log2 = env.root() / "cli_out2.txt";
    {
        std::ofstream fout(script_in2);
        fout << "tdb\n";
        fout << "master123\n";
        fout << "/user\n";
        fout << ".exit\n";
    }
    const std::string cmd2 = "\"" + cli.string() + "\" --db \"" + env.db_path().string() +
                             "\" < \"" + script_in2.string() + "\" > \"" + out_log2.string() +
                             "\" 2>&1";
    EXPECT_EQ(std::system(cmd2.c_str()), 0);

    std::ifstream fin2(out_log2);
    std::ostringstream buf2;
    buf2 << fin2.rdbuf();
    const std::string output2 = buf2.str();
    EXPECT_NE(output2.find("daksh2"), std::string::npos);
    EXPECT_NE(output2.find("editor"), std::string::npos);
}

TEST(AuthIntegration, SaveDbCommandSavesTempAndPromptsRenameForOtherDb)
{
    ScopedAuthAndDbDir env("tdb_savedb_cli_test");
    const std::filesystem::path cli(TDB_CLI_PATH);
    ASSERT_TRUE(std::filesystem::exists(cli));

    const std::filesystem::path temp_db = env.root() / "tdb.db";
    const std::filesystem::path saved_db = env.root() / "mywork.db";
    const std::filesystem::path renamed_db = env.root() / "finalwork.db";
    const std::filesystem::path script_in = env.root() / "savedb_script.txt";
    const std::filesystem::path out_log = env.root() / "savedb_out.txt";
    {
        std::ofstream fout(script_in);
        fout << "master123\n";
        fout << "CREATE TABLE notes (id INT PRIMARY KEY, body VARCHAR);\n";
        fout << "INSERT INTO notes VALUES (1, 'hello');\n";
        fout << "/savedb mywork\n";
        fout << "/savedb skipped\n";
        fout << "n\n";
        fout << "/savedb finalwork\n";
        fout << "y\n";
        fout << "SELECT * FROM notes;\n";
        fout << ".exit\n";
    }

    const std::string cmd = "\"" + cli.string() + "\" --db \"" + temp_db.string() + "\" < \"" +
                            script_in.string() + "\" > \"" + out_log.string() + "\" 2>&1";
    EXPECT_EQ(std::system(cmd.c_str()), 0);

    std::ifstream fin(out_log);
    std::ostringstream buf;
    buf << fin.rdbuf();
    const std::string output = buf.str();

    EXPECT_NE(output.find("Saved database as '"), std::string::npos);
    EXPECT_NE(output.find("tdb (mywork, tdb@tdb) >"), std::string::npos);
    EXPECT_NE(output.find("rename (y/n): Cancelled."), std::string::npos);
    EXPECT_NE(output.find("Renamed database to '"), std::string::npos);
    EXPECT_NE(output.find("tdb (finalwork, tdb@tdb) >"), std::string::npos);
    EXPECT_NE(output.find("hello"), std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(temp_db));
    EXPECT_FALSE(std::filesystem::exists(saved_db));
    EXPECT_TRUE(std::filesystem::exists(renamed_db));
}

TEST(AuthIntegration, ParentTdbUserAppliesAcrossAllDatabases)
{
    ScopedAuthAndDbDir env("tdb_tdb_user_test");
    const std::filesystem::path cli(TDB_CLI_PATH);
    ASSERT_TRUE(std::filesystem::exists(cli));

    const std::filesystem::path db1 = env.root() / "db1.db";
    const std::filesystem::path db2 = env.root() / "db2.db";
    const std::filesystem::path setup_script = env.root() / "tdb_user_setup.txt";
    const std::filesystem::path setup_log = env.root() / "tdb_user_setup.log";
    {
        std::ofstream fout(setup_script);
        fout << "master123\n";
        fout << "CREATE TABLE items (id INT PRIMARY KEY, name VARCHAR);\n";
        fout << "INSERT INTO items VALUES (1, 'alpha');\n";
        fout << ".tdb-user gview gv123 viewer {items}\n";
        fout << ".tdb-user gview gv123 viewer\n";
        fout << ".tdb-user gedit ge123 editor\n";
        fout << "/create-user dbadmin dapass admin\n";
        fout << "/switch-user dbadmin dapass\n";
        fout << ".tdb-user hacker hpass admin\n";
        fout << ".tdb-switch gview gv123\n";
        fout << "/connect-local " << db2.string() << "\n";
        fout << "SELECT * FROM orders;\n";
        fout << ".exit\n";
    }
    const std::string cmd1 = "\"" + cli.string() + "\" --db \"" + db1.string() + "\" < \"" +
                             setup_script.string() + "\" > \"" + setup_log.string() + "\" 2>&1";
    EXPECT_EQ(std::system(cmd1.c_str()), 0);

    std::ifstream fin1(setup_log);
    std::ostringstream buf1;
    buf1 << fin1.rdbuf();
    const std::string out1 = buf1.str();
    EXPECT_NE(out1.find(".tdb-user does not accept table scope parameters"), std::string::npos);
    EXPECT_NE(out1.find("Parent user 'gview' saved with role viewer (applies to all databases)."),
              std::string::npos);
    EXPECT_NE(out1.find("Parent user 'gedit' saved with role editor (applies to all databases)."),
              std::string::npos);
    EXPECT_NE(out1.find(".tdb-user requires parent superuser (tdb) privileges"), std::string::npos);
    EXPECT_NE(out1.find("Switched to parent user 'gview@tdb' (viewer)."), std::string::npos);
    EXPECT_NE(out1.find("tdb (db1, gview@tdb) >"), std::string::npos);
    EXPECT_NE(out1.find("tdb (db2, gview@tdb) >"), std::string::npos);

    // Initialize db2 with tdb
    const std::string init_db2 = "\"" + cli.string() + "\" --db \"" + db2.string() +
                                 "\" --user tdb --password master123 --exec "
                                 "\"CREATE TABLE orders (id INT PRIMARY KEY, item VARCHAR); "
                                 "INSERT INTO orders VALUES (1, 'book');\" > /dev/null 2>&1";
    EXPECT_EQ(std::system(init_db2.c_str()), 0);

    // gview can SELECT on both db1 and db2, but cannot INSERT
    EXPECT_EQ(std::system(("\"" + cli.string() + "\" --db \"" + db1.string() +
                           "\" --user gview --password gv123 --exec \"SELECT * FROM items;\" > /dev/null 2>&1")
                              .c_str()),
              0);
    EXPECT_EQ(std::system(("\"" + cli.string() + "\" --db \"" + db2.string() +
                           "\" --user gview --password gv123 --exec \"SELECT * FROM orders;\" > /dev/null 2>&1")
                              .c_str()),
              0);
    EXPECT_NE(std::system(("\"" + cli.string() + "\" --db \"" + db2.string() +
                           "\" --user gview --password gv123 --exec \"INSERT INTO orders VALUES (2, 'pen');\" > /dev/null 2>&1")
                              .c_str()),
              0);

    // gedit can INSERT on db2, but cannot DROP TABLE
    EXPECT_EQ(std::system(("\"" + cli.string() + "\" --db \"" + db2.string() +
                           "\" --user gedit --password ge123 --exec \"INSERT INTO orders VALUES (2, 'pen');\" > /dev/null 2>&1")
                              .c_str()),
              0);
    EXPECT_NE(std::system(("\"" + cli.string() + "\" --db \"" + db2.string() +
                           "\" --user gedit --password ge123 --exec \"DROP TABLE orders;\" > /dev/null 2>&1")
                              .c_str()),
              0);
}
#endif

TEST(AuthIntegration, Phase10ScopedPrincipalBlocksDisallowedTablesAcrossSubqueriesCtesAndDml)
{
    const auto dir = std::filesystem::temp_directory_path() / "tdb_phase10_scope_test";
    std::filesystem::create_directories(dir);
    const auto path = dir / "scope.db";
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));

    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        Database& db = **db_res;

        ASSERT_TRUE(db.execute("CREATE TABLE pub_t (id INT PRIMARY KEY, v INT);").has_value());
        ASSERT_TRUE(db.execute("INSERT INTO pub_t VALUES (1, 10);").has_value());
        ASSERT_TRUE(db.execute("CREATE TABLE sec_t (id INT PRIMARY KEY, v INT);").has_value());
        ASSERT_TRUE(db.execute("INSERT INTO sec_t VALUES (1, 99);").has_value());

        auto sess = db.create_session();
        AuthPrincipal viewer;
        viewer.username = "pat:test_viewer";
        viewer.role = UserRole::Viewer;
        viewer.allowed_tables.insert("pub_t");
        sess->set_principal(viewer);

        // Allowed SELECT
        EXPECT_TRUE(sess->execute("SELECT * FROM pub_t;").has_value());

        // Disallowed SELECTs (direct, JOIN, subquery, CTE, UNION)
        for (const char* sql : {
                 "SELECT * FROM sec_t;",
                 "SELECT p.id FROM pub_t p INNER JOIN sec_t s ON p.id = s.id;",
                 "SELECT id FROM pub_t WHERE id IN (SELECT id FROM sec_t);",
                 "WITH c AS (SELECT id FROM sec_t) SELECT * FROM c;",
                 "SELECT id FROM pub_t UNION SELECT id FROM sec_t;",
                 "INSERT INTO pub_t VALUES (2, 20);",
             }) {
            auto r = sess->execute(sql);
            ASSERT_FALSE(r.has_value()) << "Expected denial for: " << sql;
            EXPECT_EQ(r.error().code, ErrorCode::PermissionDenied) << sql;
        }

        // Editor scoped to pub_t cannot reference sec_t inside UPDATE/DELETE WHERE subquery
        AuthPrincipal editor;
        editor.username = "pat:test_editor";
        editor.role = UserRole::Editor;
        editor.allowed_tables.insert("pub_t");
        sess->set_principal(editor);

        EXPECT_TRUE(sess->execute("UPDATE pub_t SET v = 20 WHERE id = 1;").has_value());
        auto u_bad = sess->execute("UPDATE pub_t SET v = 30 WHERE id IN (SELECT id FROM sec_t);");
        ASSERT_FALSE(u_bad.has_value());
        EXPECT_EQ(u_bad.error().code, ErrorCode::PermissionDenied);
        auto d_bad = sess->execute("DELETE FROM pub_t WHERE EXISTS (SELECT 1 FROM sec_t);");
        ASSERT_FALSE(d_bad.has_value());
        EXPECT_EQ(d_bad.error().code, ErrorCode::PermissionDenied);
    }

    std::filesystem::remove_all(dir);
}

} // namespace
} // namespace tdb
