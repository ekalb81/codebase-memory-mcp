#include "daemon/http_workspace.h"

#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/constants.h"
#include "foundation/platform.h"
#include "foundation/workspace.h"
#include "mcp/mcp.h"
#include "pipeline/pipeline.h"

#include <yyjson/yyjson.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

bool cbm_http_workspace_current(const cbm_http_workspace_t *space) {
    char canonical[CBM_SZ_4K];
    return cbm_canonical_path(space->root, canonical, sizeof(canonical)) &&
           strcmp(cbm_normalize_path_sep(canonical), space->root) == 0;
}

static bool workspace_token(cbm_http_workspace_t *space, const char *spec, size_t n) {
    char name[CBM_SZ_128];
    if (!n || n >= sizeof(name)) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (!isalnum((unsigned char)spec[i]) && spec[i] != '_') {
            return false;
        }
    }
    memcpy(name, spec, n);
    name[n] = '\0';
    const char *token = cbm_native_getenv(name, space->token, sizeof(space->token), NULL);
    if (!token || strlen(token) < CBM_SZ_32 || strlen(token) >= sizeof(space->token) - SKIP_ONE) {
        return false;
    }
    for (const char *p = token; *p; p++) {
        if (!isalnum((unsigned char)*p) && !strchr("-._~+/=", *p)) {
            return false;
        }
    }
    if (token != space->token) {
        memcpy(space->token, token, strlen(token) + SKIP_ONE);
    }
    return cbm_unsetenv(name) == 0;
}

bool cbm_http_workspace_open(cbm_http_workspace_t *space, const char *spec, bool readonly) {
    const char *sep = strchr(spec, '=');
    if (!sep || !sep[SKIP_ONE] || !workspace_token(space, spec, (size_t)(sep - spec)) ||
        !cbm_canonical_path(sep + SKIP_ONE, space->root, sizeof(space->root))) {
        return false;
    }
    cbm_normalize_path_sep(space->root);
    cbm_dir_t *dir = cbm_opendir(space->root);
    if (!dir) {
        return false;
    }
    cbm_closedir(dir);
    char configured[CBM_SZ_4K];
    const char *allowed = cbm_safe_getenv("CBM_ALLOWED_ROOT", configured, sizeof(configured), NULL);
    char boundary[CBM_SZ_4K];
    if (allowed && *allowed &&
        (!cbm_canonical_path(allowed, boundary, sizeof(boundary)) ||
         !cbm_path_within_root(cbm_normalize_path_sep(boundary), space->root))) {
        return false;
    }
    char reason[CBM_SZ_512];
    if (strlen(space->root) >= CBM_SZ_1K ||
        !cbm_workspace_root_allowed(
            space->root, cbm_workspace_home_dir(), cbm_workspace_cache_dir(),
            allowed && *allowed ? boundary : NULL, reason, sizeof(reason))) {
        return false;
    }
    char *name = cbm_project_name_from_path(space->root);
    bool ok = name && *name && strlen(name) < sizeof(space->project);
    if (ok) {
        memcpy(space->project, name, strlen(name) + SKIP_ONE);
        space->readonly = readonly;
    }
    cbm_http_result_free(name);
    return ok;
}

bool cbm_http_valid_object(yyjson_val *object) {
    if (!yyjson_is_obj(object) || yyjson_obj_size(object) > CBM_SZ_128) {
        return false;
    }
    size_t i;
    size_t n;
    yyjson_val *key;
    yyjson_val *value;
    yyjson_obj_foreach(object, i, n, key, value) {
        const char *text = yyjson_get_str(key);
        if (strlen(text) != yyjson_get_len(key) || yyjson_obj_get(object, text) != value ||
            (yyjson_is_str(value) && strlen(yyjson_get_str(value)) != yyjson_get_len(value))) {
            return false;
        }
    }
    return true;
}

static bool workspace_tool(const cbm_http_workspace_t *space, const char *name) {
    static const char *const read_tools[] = {
        "search_graph",     "query_graph",          "trace_path",       "get_code_snippet",
        "get_file_outline", "get_graph_schema",     "get_architecture", "search_code",
        "index_status",     "check_index_coverage", "detect_changes",
    };
    if (!name) {
        return false;
    }
    for (size_t i = 0; i < sizeof(read_tools) / sizeof(*read_tools); i++) {
        if (strcmp(name, read_tools[i]) == 0) {
            return true;
        }
    }
    return !space->readonly && strcmp(name, "index_repository") == 0;
}

static bool pinned_option(const char *key) {
    return strcmp(key, "project") == 0 || strcmp(key, "repo_path") == 0 ||
           strcmp(key, "name") == 0 || strcmp(key, "index_worktree") == 0 ||
           strcmp(key, "target_projects") == 0 || strcmp(key, "persistence") == 0;
}

static void workspace_schema(yyjson_mut_val *schema, bool indexing) {
    yyjson_mut_val *properties = yyjson_mut_obj_get(schema, "properties");
    yyjson_mut_obj_iter props = yyjson_mut_obj_iter_with(properties);
    yyjson_mut_val *key = NULL;
    while ((key = yyjson_mut_obj_iter_next(&props))) {
        const char *field = yyjson_mut_get_str(key);
        if ((indexing && pinned_option(field)) || strcmp(field, "project") == 0) {
            yyjson_mut_obj_iter_remove(&props);
        }
    }
    yyjson_mut_val *required = yyjson_mut_obj_get(schema, "required");
    yyjson_mut_arr_iter items = yyjson_mut_arr_iter_with(required);
    yyjson_mut_val *item = NULL;
    while ((item = yyjson_mut_arr_iter_next(&items))) {
        if (yyjson_mut_equals_str(item, "project") || yyjson_mut_equals_str(item, "repo_path")) {
            yyjson_mut_arr_iter_remove(&items);
        }
    }
    if (indexing) {
        yyjson_mut_val *mode = yyjson_mut_obj_get(properties, "mode");
        yyjson_mut_arr_iter modes = yyjson_mut_arr_iter_with(yyjson_mut_obj_get(mode, "enum"));
        while ((item = yyjson_mut_arr_iter_next(&modes))) {
            if (yyjson_mut_equals_str(item, "cross-repo-intelligence")) {
                yyjson_mut_arr_iter_remove(&modes);
            }
        }
    }
}

char *cbm_http_workspace_tools(const cbm_http_workspace_t *space) {
    char *all = cbm_mcp_tools_list();
    yyjson_doc *source = all ? yyjson_read(all, strlen(all), 0) : NULL;
    cbm_http_result_free(all);
    yyjson_mut_doc *doc = source ? yyjson_doc_mut_copy(source, NULL) : NULL;
    yyjson_doc_free(source);
    if (!doc) {
        return NULL;
    }
    yyjson_mut_val *tools = yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "tools");
    yyjson_mut_arr_iter it = yyjson_mut_arr_iter_with(tools);
    yyjson_mut_val *tool = NULL;
    while ((tool = yyjson_mut_arr_iter_next(&it))) {
        const char *name = yyjson_mut_get_str(yyjson_mut_obj_get(tool, "name"));
        if (!workspace_tool(space, name)) {
            yyjson_mut_arr_iter_remove(&it);
            continue;
        }
        workspace_schema(yyjson_mut_obj_get(tool, "inputSchema"),
                         strcmp(name, "index_repository") == 0);
    }
    char *json = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    return json;
}

static bool workspace_args(const cbm_http_workspace_t *space, yyjson_val *args, bool indexing) {
    if (!args) {
        return true;
    }
    if (!cbm_http_valid_object(args)) {
        return false;
    }
    size_t i;
    size_t count;
    yyjson_val *key;
    yyjson_val *value;
    yyjson_obj_foreach(args, i, count, key, value) {
        const char *field = yyjson_get_str(key);
        if (strcmp(field, "project") == 0 && yyjson_equals_str(value, space->project)) {
            continue;
        }
        if (indexing && strcmp(field, "repo_path") == 0 && yyjson_equals_str(value, space->root)) {
            continue;
        }
        if (pinned_option(field) || strcmp(field, "project_name") == 0 ||
            strcmp(field, "project_id") == 0 || strcmp(field, "projectName") == 0) {
            return false;
        }
        if (indexing && strcmp(field, "mode") == 0 && !yyjson_equals_str(value, "full") &&
            !yyjson_equals_str(value, "moderate") && !yyjson_equals_str(value, "fast")) {
            return false;
        }
    }
    return true;
}

char *cbm_http_workspace_call(const cbm_http_workspace_t *space, yyjson_doc *request) {
    yyjson_val *params = yyjson_obj_get(yyjson_doc_get_root(request), "params");
    const char *name = yyjson_get_str(yyjson_obj_get(params, "name"));
    if (!workspace_tool(space, name) || !cbm_http_workspace_current(space)) {
        return NULL;
    }
    bool indexing = strcmp(name, "index_repository") == 0;
    if (!workspace_args(space, yyjson_obj_get(params, "arguments"), indexing)) {
        return NULL;
    }
    yyjson_mut_doc *doc = yyjson_doc_mut_copy(request, NULL);
    if (!doc) {
        return NULL;
    }
    yyjson_mut_val *body = yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "params");
    yyjson_mut_val *args = yyjson_mut_obj_get(body, "arguments");
    if (!args) {
        args = yyjson_mut_obj_add_obj(doc, body, "arguments");
    }
    yyjson_mut_obj_remove_key(args, "project");
    yyjson_mut_obj_remove_key(args, "repo_path");
    bool ok = indexing ? yyjson_mut_obj_add_str(doc, args, "repo_path", space->root) &&
                             yyjson_mut_obj_add_bool(doc, args, "index_worktree", true)
                       : yyjson_mut_obj_add_str(doc, args, "project", space->root);
    char *json = ok ? yyjson_mut_write(doc, 0, NULL) : NULL;
    yyjson_mut_doc_free(doc);
    return json;
}
