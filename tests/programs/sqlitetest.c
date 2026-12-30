/* sqlitetest.c -- Real third-party Windows x64 sqlite3.dll loader, verifier & CLI.
 * Dynamically loads an unmodified Windows sqlite3.dll (default: C:\Software\SQLiteDB\sqlite3.dll)
 * and executes genuine SQL queries against exFAT C:\ databases.
 *
 * Usage:
 *   sqlitetest                                 -> full persistence + SQL self-test on
 * C:\petra_sqltest.db sqlitetest <db.sqlite> "<SQL query>"       -> execute SQL on any .db file and
 * print rows sqlitetest --dll <path\sqlite3.dll> ...    -> override sqlite3.dll path
 */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct sqlite3 sqlite3;
typedef int (*sqlite3_callback)(void *, int, char **, char **);

typedef const char *(*FnLibVersion)(void);
typedef int (*FnOpen)(const char *, sqlite3 **);
typedef int (*FnClose)(sqlite3 *);
typedef int (*FnExec)(sqlite3 *, const char *, sqlite3_callback, void *, char **);
typedef void (*FnFree)(void *);
typedef const char *(*FnErrmsg)(sqlite3 *);

static int g_row_count = 0;
static int g_verify_sum = 0;
static int g_integrity_ok = 0;

static int print_cb(void *ud, int argc, char **argv, char **cols)
{
    int *hdr = (int *)ud;
    if (hdr && !*hdr) {
        for (int i = 0; i < argc; i++) {
            printf("%s%s", i ? " | " : "", cols[i] ? cols[i] : "?");
        }
        printf("\n");
        *hdr = 1;
    }

    for (int i = 0; i < argc; i++) {
        printf("%s%s", i ? " | " : "", argv[i] ? argv[i] : "NULL");
    }
    printf("\n");
    g_row_count++;
    return 0;
}

static int verify_sum_cb(void *ud, int argc, char **argv, char **cols)
{
    (void)ud;
    (void)cols;

    if (argc >= 2 && argv[0] && argv[1]) {
        g_row_count = atoi(argv[0]);
        g_verify_sum = atoi(argv[1]);
    }

    return 0;
}

static int integrity_cb(void *ud, int argc, char **argv, char **cols)
{
    (void)ud;
    (void)cols;

    if (argc >= 1 && argv[0] && strcmp(argv[0], "ok") == 0) {
        g_integrity_ok = 1;
    }

    return 0;
}

int main(int argc, char **argv)
{
    const char *dll_path = "C:\\Software\\SQLiteDB\\sqlite3.dll";
    const char *db_path = NULL;
    const char *sql_query = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--dll") == 0 && i + 1 < argc) {
            dll_path = argv[++i];
        } else if (!db_path) {
            db_path = argv[i];
        } else if (!sql_query) {
            sql_query = argv[i];
        }
    }

    HMODULE h = LoadLibraryA(dll_path);
    if (!h) {
        /* Fallback to local directory or C:\sqlite3.dll */
        h = LoadLibraryA("C:\\sqlite3.dll");
    }

    if (!h) {
        printf("sqlitetest: FAIL LoadLibraryA(%s) err=%lu\n", dll_path, GetLastError());
        return 1;
    }

    FnLibVersion p_ver = (FnLibVersion)GetProcAddress(h, "sqlite3_libversion");
    FnOpen p_open = (FnOpen)GetProcAddress(h, "sqlite3_open");
    FnClose p_close = (FnClose)GetProcAddress(h, "sqlite3_close");
    FnExec p_exec = (FnExec)GetProcAddress(h, "sqlite3_exec");
    FnFree p_free = (FnFree)GetProcAddress(h, "sqlite3_free");

    FnErrmsg p_errmsg = (FnErrmsg)GetProcAddress(h, "sqlite3_errmsg");
    if (!p_ver || !p_open || !p_close || !p_exec || !p_free || !p_errmsg) {
        printf("sqlitetest: FAIL missing sqlite3.dll export\n");
        return 1;
    }

    printf("sqlitetest: loaded real Windows sqlite3.dll v%s\n", p_ver());
    fflush(stdout);

    if (db_path && sql_query) {
        sqlite3 *db = NULL;
        if (p_open(db_path, &db) != 0) {
            printf("sqlitetest: open %s failed: %s\n", db_path, db ? p_errmsg(db) : "oom");

            if (db) {
                p_close(db);
            }

            return 1;
        }

        char *err = NULL;
        int hdr = 0;
        g_row_count = 0;

        int rc = p_exec(db, sql_query, print_cb, &hdr, &err);
        if (rc != 0) {
            printf("sqlitetest: SQL error: %s\n", err ? err : p_errmsg(db));

            if (err) {
                p_free(err);
            }

            p_close(db);
            return 1;
        }

        printf("(%d row(s))\n", g_row_count);
        p_close(db);
        return 0;
    }

    /* Full persistence + transaction + index + join + integrity_check self-test */
    const char *test_db = db_path ? db_path : "C:\\petra_sqltest.db";
    DeleteFileA(test_db);

    sqlite3 *db = NULL;
    char *err = NULL;

    if (p_open(test_db, &db) != 0) {
        printf("sqlitetest: FAIL open %s: %s\n", test_db, db ? p_errmsg(db) : "oom");
        return 1;
    }

    const char *init_sql = "PRAGMA journal_mode=DELETE;"
                           "CREATE TABLE items (id INTEGER PRIMARY KEY, cat TEXT, val INTEGER);"
                           "CREATE TABLE cats  (name TEXT PRIMARY KEY, mult INTEGER);"
                           "INSERT INTO cats VALUES ('gpu', 2), ('cpu', 1);"
                           "BEGIN TRANSACTION;";
    if (p_exec(db, init_sql, NULL, NULL, &err) != 0) {
        printf("sqlitetest: FAIL init SQL: %s\n", err ? err : p_errmsg(db));

        if (err) {
            p_free(err);
        }

        p_close(db);
        return 1;
    }

    for (int i = 1; i <= 50; i++) {
        char stmt[128];
        snprintf(stmt, sizeof stmt, "INSERT INTO items VALUES (%d, '%s', %d);", i,
                 (i & 1) ? "gpu" : "cpu", i * 10);

        if (p_exec(db, stmt, NULL, NULL, &err) != 0) {
            printf("sqlitetest: FAIL insert %d: %s\n", i, err ? err : p_errmsg(db));

            if (err) {
                p_free(err);
            }

            p_close(db);
            return 1;
        }
    }

    if (p_exec(db, "COMMIT; CREATE INDEX idx_cat ON items(cat);", NULL, NULL, &err) != 0) {
        printf("sqlitetest: FAIL commit/index: %s\n", err ? err : p_errmsg(db));

        if (err) {
            p_free(err);
        }

        p_close(db);
        return 1;
    }

    p_close(db);

    /* Re-open from exFAT disk to verify real persistence + join + integrity_check */
    if (p_open(test_db, &db) != 0) {
        printf("sqlitetest: FAIL reopen %s\n", test_db);
        return 1;
    }

    g_row_count = 0;
    g_verify_sum = 0;

    const char *q = "SELECT COUNT(*), SUM(items.val * cats.mult) "
                    "FROM items JOIN cats ON items.cat = cats.name;";
    if (p_exec(db, q, verify_sum_cb, NULL, &err) != 0) {
        printf("sqlitetest: FAIL join query: %s\n", err ? err : p_errmsg(db));

        if (err) {
            p_free(err);
        }

        p_close(db);
        return 1;
    }

    g_integrity_ok = 0;

    if (p_exec(db, "PRAGMA integrity_check;", integrity_cb, NULL, &err) != 0) {
        printf("sqlitetest: FAIL integrity_check: %s\n", err ? err : p_errmsg(db));

        if (err) {
            p_free(err);
        }

        p_close(db);
        return 1;
    }

    p_close(db);
    DeleteFileA(test_db);

    /* Expected: odd i (1,3..49): 25 nums, sum = 25*25 = 625, *10*2 = 12500
                 even i (2,4..50): 25 nums, sum = 25*26 = 650, *10*1 = 6500
                 total = 19000, count = 50. */
    if (g_row_count != 50 || g_verify_sum != 19000 || !g_integrity_ok) {
        printf("sqlitetest: FAIL count=%d (exp 50) sum=%d (exp 19000) integrity=%d\n", g_row_count,
               g_verify_sum, g_integrity_ok);
        return 1;
    }

    printf("sqlitetest: PASS (50 rows, JOIN sum=%d, PRAGMA integrity_check=ok on exFAT C:)\n",
           g_verify_sum);
    return 0;
}
