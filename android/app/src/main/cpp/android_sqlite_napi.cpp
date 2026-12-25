#include <node_api.h>
#include <sqlite3.h>
#include <android/log.h>

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#define LOG_TAG "FreeLLM_SQLite_NAPI"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

struct DbWrapper {
    sqlite3* db = nullptr;
};

struct StmtWrapper {
    sqlite3* db = nullptr;
    sqlite3_stmt* stmt = nullptr;
};

static void finalize_db(napi_env env, void* finalize_data, void* finalize_hint) {
    auto* wrap = static_cast<DbWrapper*>(finalize_data);
    if (wrap) {
        if (wrap->db) {
            sqlite3_close_v2(wrap->db);
            wrap->db = nullptr;
        }
        delete wrap;
    }
}

static void finalize_stmt(napi_env env, void* finalize_data, void* finalize_hint) {
    auto* wrap = static_cast<StmtWrapper*>(finalize_data);
    if (wrap) {
        if (wrap->stmt) {
            sqlite3_finalize(wrap->stmt);
            wrap->stmt = nullptr;
        }
        delete wrap;
    }
}

static void bind_single_value(napi_env env, sqlite3_stmt* stmt, int index, napi_value val) {
    napi_valuetype type;
    napi_typeof(env, val, &type);

    if (type == napi_null || type == napi_undefined) {
        sqlite3_bind_null(stmt, index);
    } else if (type == napi_number) {
        double dval;
        napi_get_value_double(env, val, &dval);
        int64_t ival = static_cast<int64_t>(dval);
        if (static_cast<double>(ival) == dval) {
            sqlite3_bind_int64(stmt, index, ival);
        } else {
            sqlite3_bind_double(stmt, index, dval);
        }
    } else if (type == napi_boolean) {
        bool bval;
        napi_get_value_bool(env, val, &bval);
        sqlite3_bind_int(stmt, index, bval ? 1 : 0);
    } else if (type == napi_string) {
        size_t str_len = 0;
        napi_get_value_string_utf8(env, val, nullptr, 0, &str_len);
        std::string str(str_len, '\0');
        napi_get_value_string_utf8(env, val, &str[0], str_len + 1, nullptr);
        sqlite3_bind_text(stmt, index, str.c_str(), static_cast<int>(str.size()), SQLITE_TRANSIENT);
    } else {
        bool is_buffer = false;
        napi_is_buffer(env, val, &is_buffer);
        if (is_buffer) {
            void* buf_data = nullptr;
            size_t buf_len = 0;
            napi_get_buffer_info(env, val, &buf_data, &buf_len);
            sqlite3_bind_blob(stmt, index, buf_data, static_cast<int>(buf_len), SQLITE_TRANSIENT);
        } else {
            size_t str_len = 0;
            napi_value str_val;
            napi_coerce_to_string(env, val, &str_val);
            napi_get_value_string_utf8(env, str_val, nullptr, 0, &str_len);
            std::string str(str_len, '\0');
            napi_get_value_string_utf8(env, str_val, &str[0], str_len + 1, nullptr);
            sqlite3_bind_text(stmt, index, str.c_str(), static_cast<int>(str.size()), SQLITE_TRANSIENT);
        }
    }
}

static void bind_params(napi_env env, sqlite3_stmt* stmt, size_t argc, napi_value* argv) {
    sqlite3_reset(stmt);
    sqlite3_clear_bindings(stmt);

    if (argc == 0) return;

    bool is_array = false;
    if (argc == 1) {
        napi_is_array(env, argv[0], &is_array);
    }

    if (argc == 1 && !is_array) {
        napi_valuetype type;
        napi_typeof(env, argv[0], &type);
        if (type == napi_object) {
            int param_count = sqlite3_bind_parameter_count(stmt);
            for (int i = 1; i <= param_count; ++i) {
                const char* param_name = sqlite3_bind_parameter_name(stmt, i);
                if (param_name && (param_name[0] == '@' || param_name[0] == '$' || param_name[0] == ':')) {
                    const char* prop_name = param_name + 1;
                    napi_value prop_val;
                    if (napi_get_named_property(env, argv[0], prop_name, &prop_val) == napi_ok) {
                        bind_single_value(env, stmt, i, prop_val);
                    } else {
                        sqlite3_bind_null(stmt, i);
                    }
                }
            }
            return;
        }
    }

    if (argc == 1 && is_array) {
        uint32_t len = 0;
        napi_get_array_length(env, argv[0], &len);
        for (uint32_t i = 0; i < len; ++i) {
            napi_value elem;
            napi_get_element(env, argv[0], i, &elem);
            bind_single_value(env, stmt, static_cast<int>(i + 1), elem);
        }
        return;
    }

    for (size_t i = 0; i < argc; ++i) {
        bind_single_value(env, stmt, static_cast<int>(i + 1), argv[i]);
    }
}

static napi_value column_to_js(napi_env env, sqlite3_stmt* stmt, int col) {
    int type = sqlite3_column_type(stmt, col);
    napi_value val;
    switch (type) {
        case SQLITE_INTEGER:
            napi_create_int64(env, sqlite3_column_int64(stmt, col), &val);
            break;
        case SQLITE_FLOAT:
            napi_create_double(env, sqlite3_column_double(stmt, col), &val);
            break;
        case SQLITE_TEXT: {
            const char* txt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, col));
            int len = sqlite3_column_bytes(stmt, col);
            napi_create_string_utf8(env, txt ? txt : "", len, &val);
            break;
        }
        case SQLITE_BLOB: {
            const void* blob = sqlite3_column_blob(stmt, col);
            int len = sqlite3_column_bytes(stmt, col);
            void* data;
            napi_create_arraybuffer(env, len, &data, &val);
            if (len > 0 && blob && data) {
                std::memcpy(data, blob, len);
            }
            break;
        }
        case SQLITE_NULL:
        default:
            napi_get_null(env, &val);
            break;
    }
    return val;
}

static napi_value row_to_js(napi_env env, sqlite3_stmt* stmt) {
    napi_value obj;
    napi_create_object(env, &obj);
    int cols = sqlite3_column_count(stmt);
    for (int i = 0; i < cols; ++i) {
        const char* name = sqlite3_column_name(stmt, i);
        napi_value val = column_to_js(env, stmt, i);
        napi_set_named_property(env, obj, name ? name : "", val);
    }
    return obj;
}

// Stmt.get(...params)
static napi_value stmt_get(napi_env env, napi_callback_info info) {
    size_t argc = 16;
    napi_value argv[16];
    napi_value this_arg;
    napi_get_cb_info(env, info, &argc, argv, &this_arg, nullptr);

    StmtWrapper* wrap = nullptr;
    napi_unwrap(env, this_arg, reinterpret_cast<void**>(&wrap));
    if (!wrap || !wrap->stmt) {
        napi_throw_error(env, nullptr, "Statement is closed");
        return nullptr;
    }

    bind_params(env, wrap->stmt, argc, argv);
    int rc = sqlite3_step(wrap->stmt);
    napi_value result;
    if (rc == SQLITE_ROW) {
        result = row_to_js(env, wrap->stmt);
    } else {
        napi_get_undefined(env, &result);
    }
    sqlite3_reset(wrap->stmt);
    return result;
}

// Stmt.all(...params)
static napi_value stmt_all(napi_env env, napi_callback_info info) {
    size_t argc = 16;
    napi_value argv[16];
    napi_value this_arg;
    napi_get_cb_info(env, info, &argc, argv, &this_arg, nullptr);

    StmtWrapper* wrap = nullptr;
    napi_unwrap(env, this_arg, reinterpret_cast<void**>(&wrap));
    if (!wrap || !wrap->stmt) {
        napi_throw_error(env, nullptr, "Statement is closed");
        return nullptr;
    }

    bind_params(env, wrap->stmt, argc, argv);
    napi_value arr;
    napi_create_array(env, &arr);
    uint32_t index = 0;

    while (sqlite3_step(wrap->stmt) == SQLITE_ROW) {
        napi_value row = row_to_js(env, wrap->stmt);
        napi_set_element(env, arr, index++, row);
    }
    sqlite3_reset(wrap->stmt);
    return arr;
}

// Stmt.run(...params)
static napi_value stmt_run(napi_env env, napi_callback_info info) {
    size_t argc = 16;
    napi_value argv[16];
    napi_value this_arg;
    napi_get_cb_info(env, info, &argc, argv, &this_arg, nullptr);

    StmtWrapper* wrap = nullptr;
    napi_unwrap(env, this_arg, reinterpret_cast<void**>(&wrap));
    if (!wrap || !wrap->stmt) {
        napi_throw_error(env, nullptr, "Statement is closed");
        return nullptr;
    }

    bind_params(env, wrap->stmt, argc, argv);
    int rc = sqlite3_step(wrap->stmt);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
        const char* err = sqlite3_errmsg(wrap->db);
        sqlite3_reset(wrap->stmt);
        napi_throw_error(env, nullptr, err ? err : "SQLite run error");
        return nullptr;
    }

    int changes = sqlite3_changes(wrap->db);
    int64_t last_id = sqlite3_last_insert_rowid(wrap->db);
    sqlite3_reset(wrap->stmt);

    napi_value res_obj;
    napi_create_object(env, &res_obj);
    napi_value val_changes, val_id;
    napi_create_int32(env, changes, &val_changes);
    napi_create_int64(env, last_id, &val_id);
    napi_set_named_property(env, res_obj, "changes", val_changes);
    napi_set_named_property(env, res_obj, "lastInsertRowid", val_id);
    return res_obj;
}

// Db.prepare(sql)
static napi_value db_prepare(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1];
    napi_value this_arg;
    napi_get_cb_info(env, info, &argc, argv, &this_arg, nullptr);

    DbWrapper* wrap = nullptr;
    napi_unwrap(env, this_arg, reinterpret_cast<void**>(&wrap));
    if (!wrap || !wrap->db) {
        napi_throw_error(env, nullptr, "Database is closed");
        return nullptr;
    }

    size_t str_len = 0;
    napi_get_value_string_utf8(env, argv[0], nullptr, 0, &str_len);
    std::string sql(str_len, '\0');
    napi_get_value_string_utf8(env, argv[0], &sql[0], str_len + 1, nullptr);

    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(wrap->db, sql.c_str(), static_cast<int>(sql.size()), &stmt, nullptr);
    if (rc != SQLITE_OK) {
        const char* err = sqlite3_errmsg(wrap->db);
        napi_throw_error(env, nullptr, err ? err : "Failed to prepare SQL statement");
        return nullptr;
    }

    auto* stmt_wrap = new StmtWrapper{wrap->db, stmt};
    napi_value stmt_obj;
    napi_create_object(env, &stmt_obj);
    napi_wrap(env, stmt_obj, stmt_wrap, finalize_stmt, nullptr, nullptr);

    napi_value fn_get, fn_all, fn_run;
    napi_create_function(env, "get", NAPI_AUTO_LENGTH, stmt_get, nullptr, &fn_get);
    napi_create_function(env, "all", NAPI_AUTO_LENGTH, stmt_all, nullptr, &fn_all);
    napi_create_function(env, "run", NAPI_AUTO_LENGTH, stmt_run, nullptr, &fn_run);

    napi_set_named_property(env, stmt_obj, "get", fn_get);
    napi_set_named_property(env, stmt_obj, "all", fn_all);
    napi_set_named_property(env, stmt_obj, "run", fn_run);
    return stmt_obj;
}

// Db.exec(sql)
static napi_value db_exec(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1];
    napi_value this_arg;
    napi_get_cb_info(env, info, &argc, argv, &this_arg, nullptr);

    DbWrapper* wrap = nullptr;
    napi_unwrap(env, this_arg, reinterpret_cast<void**>(&wrap));
    if (!wrap || !wrap->db) {
        napi_throw_error(env, nullptr, "Database is closed");
        return nullptr;
    }

    size_t str_len = 0;
    napi_get_value_string_utf8(env, argv[0], nullptr, 0, &str_len);
    std::string sql(str_len, '\0');
    napi_get_value_string_utf8(env, argv[0], &sql[0], str_len + 1, nullptr);

    char* errmsg = nullptr;
    int rc = sqlite3_exec(wrap->db, sql.c_str(), nullptr, nullptr, &errmsg);
    if (rc != SQLITE_OK) {
        std::string err = errmsg ? errmsg : "exec error";
        if (errmsg) sqlite3_free(errmsg);
        napi_throw_error(env, nullptr, err.c_str());
        return nullptr;
    }
    return nullptr;
}

// Db.pragma(source)
static napi_value db_pragma(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1];
    napi_value this_arg;
    napi_get_cb_info(env, info, &argc, argv, &this_arg, nullptr);

    DbWrapper* wrap = nullptr;
    napi_unwrap(env, this_arg, reinterpret_cast<void**>(&wrap));
    if (!wrap || !wrap->db) {
        napi_throw_error(env, nullptr, "Database is closed");
        return nullptr;
    }

    size_t str_len = 0;
    napi_get_value_string_utf8(env, argv[0], nullptr, 0, &str_len);
    std::string pragma_sql = "PRAGMA " + std::string(str_len, '\0');
    napi_get_value_string_utf8(env, argv[0], &pragma_sql[7], str_len + 1, nullptr);

    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(wrap->db, pragma_sql.c_str(), static_cast<int>(pragma_sql.size()), &stmt, nullptr);
    if (rc != SQLITE_OK) {
        napi_value arr;
        napi_create_array(env, &arr);
        return arr;
    }

    napi_value arr;
    napi_create_array(env, &arr);
    uint32_t index = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        napi_value row = row_to_js(env, stmt);
        napi_set_element(env, arr, index++, row);
    }
    sqlite3_finalize(stmt);
    return arr;
}

// Db.close()
static napi_value db_close(napi_env env, napi_callback_info info) {
    napi_value this_arg;
    napi_get_cb_info(env, info, nullptr, nullptr, &this_arg, nullptr);

    DbWrapper* wrap = nullptr;
    napi_unwrap(env, this_arg, reinterpret_cast<void**>(&wrap));
    if (wrap && wrap->db) {
        sqlite3_close_v2(wrap->db);
        wrap->db = nullptr;
    }
    return nullptr;
}

// openDatabase(path)
static napi_value open_database(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1];
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);

    size_t str_len = 0;
    napi_get_value_string_utf8(env, argv[0], nullptr, 0, &str_len);
    std::string db_path(str_len, '\0');
    napi_get_value_string_utf8(env, argv[0], &db_path[0], str_len + 1, nullptr);

    sqlite3* db = nullptr;
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX;
    int rc = sqlite3_open_v2(db_path.c_str(), &db, flags, nullptr);
    if (rc != SQLITE_OK) {
        const char* err = db ? sqlite3_errmsg(db) : "Failed to open SQLite database";
        if (db) sqlite3_close_v2(db);
        napi_throw_error(env, nullptr, err);
        return nullptr;
    }

    sqlite3_busy_timeout(db, 10000);

    auto* wrap = new DbWrapper{db};
    napi_value db_obj;
    napi_create_object(env, &db_obj);
    napi_wrap(env, db_obj, wrap, finalize_db, nullptr, nullptr);

    napi_value fn_prepare, fn_exec, fn_pragma, fn_close;
    napi_create_function(env, "prepare", NAPI_AUTO_LENGTH, db_prepare, nullptr, &fn_prepare);
    napi_create_function(env, "exec", NAPI_AUTO_LENGTH, db_exec, nullptr, &fn_exec);
    napi_create_function(env, "pragma", NAPI_AUTO_LENGTH, db_pragma, nullptr, &fn_pragma);
    napi_create_function(env, "close", NAPI_AUTO_LENGTH, db_close, nullptr, &fn_close);

    napi_set_named_property(env, db_obj, "prepare", fn_prepare);
    napi_set_named_property(env, db_obj, "exec", fn_exec);
    napi_set_named_property(env, db_obj, "pragma", fn_pragma);
    napi_set_named_property(env, db_obj, "close", fn_close);
    return db_obj;
}

// Module initialization
static napi_value Init(napi_env env, napi_value exports) {
    napi_value fn_open;
    napi_create_function(env, "openDatabase", NAPI_AUTO_LENGTH, open_database, nullptr, &fn_open);
    napi_set_named_property(env, exports, "openDatabase", fn_open);
    return exports;
}

NAPI_MODULE(android_sqlite, Init)
