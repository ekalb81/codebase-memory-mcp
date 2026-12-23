#include "daemon/http_mcp.h"

#include "daemon/application.h"
#include "daemon/bootstrap.h"
#include "daemon/frontend.h"
#include "daemon/http_workspace.h"
#include "daemon/runtime.h"
#include "foundation/compat.h"
#include "foundation/compat_thread.h"
#include "foundation/constants.h"
#include "foundation/mem_core.h"
#include "foundation/platform.h"
#include "foundation/secure_random.h"
#include "mcp/mcp.h"
#include "ui/httpd.h"

#include <stdatomic.h>
#include <stdint.h>
#include <yyjson/yyjson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    HTTP_WORKERS = 32,
    HTTP_SESSIONS = CBM_DAEMON_RUNTIME_CLIENT_LIMIT - 16,
    HTTP_ROOTS = 64,
    HTTP_POLL_MS = 50,
    HTTP_CLOSE_MS = 5000,
    HTTP_REQUEST_MS = 24 * 60 * 60 * 1000,
    HTTP_MAX_SECONDS = 7 * 24 * 60 * 60,
    HTTP_SESSION_DEFAULT = 30 * 60,
    HTTP_MAX_PORT = 65535,
    HTTP_HEX_SHIFT = 4,
    HTTP_HEX_MASK = 15,
    HTTP_RETRY_US = 1000,
    HTTP_OK = 200,
    HTTP_ACCEPTED = 202,
    HTTP_NO_CONTENT = 204,
    HTTP_BAD_REQUEST = 400,
    HTTP_UNAUTHORIZED = 401,
    HTTP_FORBIDDEN = 403,
    HTTP_NOT_FOUND = 404,
    HTTP_METHOD_NOT_ALLOWED = 405,
    HTTP_UNSUPPORTED_MEDIA = 415,
    HTTP_INTERNAL_ERROR = 500,
    HTTP_UNAVAILABLE = 503,
};

#define JSON_HEADERS "Content-Type: application/json\r\nCache-Control: no-store\r\n"

typedef struct {
    const cbm_http_workspace_t *space;
    cbm_daemon_runtime_client_t *client;
    char id[CBM_SZ_64 + SKIP_ONE];
    char version[CBM_SZ_32];
    uint64_t touched;
    yyjson_val *active;
    cbm_daemon_runtime_application_token_t token;
    bool closing;
} http_session_t;

typedef struct {
    const cbm_daemon_bootstrap_config_t *bootstrap;
    cbm_mutex_t lock;
    cbm_mutex_t starting;
    atomic_int *stop;
    int port;
    uint64_t session_ms;
    uint64_t idle_ms;
    size_t count;
    cbm_http_workspace_t roots[HTTP_ROOTS];
    http_session_t sessions[HTTP_SESSIONS];
} http_server_t;

typedef struct {
    http_server_t *server;
    cbm_http_conn_t *conn;
    cbm_thread_t thread;
    bool running;
    atomic_bool done;
} http_worker_t;

static bool parse_number(const char *arg, unsigned limit, unsigned *out) {
    if (!*arg || strspn(arg, "0123456789") != strlen(arg)) {
        return false;
    }
    unsigned long n = strtoul(arg, NULL, CBM_DECIMAL_BASE);
    if (n > limit) {
        return false;
    }
    *out = (unsigned)n;
    return true;
}

static bool bind_workspace(http_server_t *server, const char *spec, bool readonly) {
    if (server->count == HTTP_ROOTS) {
        return false;
    }
    cbm_http_workspace_t *space = &server->roots[server->count];
    if (!cbm_http_workspace_open(space, spec, readonly)) {
        return false;
    }
    for (size_t i = 0; i < server->count; i++) {
        const cbm_http_workspace_t *prev = &server->roots[i];
        if (strcmp(space->token, prev->token) == 0 ||
            (strcmp(space->project, prev->project) == 0 && strcmp(space->root, prev->root) != 0)) {
            return false;
        }
    }
    server->count++;
    return true;
}

static bool parse_options(http_server_t *server, int argc, char **argv) {
    unsigned port = 0;
    unsigned idle = 0;
    unsigned ttl = HTTP_SESSION_DEFAULT;
    if (!parse_number(argv[SKIP_ONE] + sizeof("--mcp-http=") - SKIP_ONE, HTTP_MAX_PORT, &port)) {
        return false;
    }
    for (int i = CBM_SZ_2; i < argc; i++) {
        const char *s = argv[i];
        const char *value = strchr(s, '=');
        if (!value) {
            return false;
        }
        value++;
        if (strncmp(s, "--http-idle-seconds=", sizeof("--http-idle-seconds=") - SKIP_ONE) == 0) {
            if (!parse_number(value, HTTP_MAX_SECONDS, &idle)) {
                return false;
            }
        } else if (strncmp(s, "--http-session-seconds=",
                           sizeof("--http-session-seconds=") - SKIP_ONE) == 0) {
            if (!parse_number(value, HTTP_MAX_SECONDS, &ttl) || !ttl) {
                return false;
            }
        } else {
            bool readonly =
                strncmp(s, "--http-readonly=", sizeof("--http-readonly=") - SKIP_ONE) == 0;
            if ((!readonly &&
                 strncmp(s, "--http-workspace=", sizeof("--http-workspace=") - SKIP_ONE) != 0) ||
                !bind_workspace(server, value, readonly)) {
                return false;
            }
        }
    }
    server->port = (int)port;
    server->session_ms = (uint64_t)ttl * CBM_MSEC_PER_SEC;
    server->idle_ms = (uint64_t)idle * CBM_MSEC_PER_SEC;
    return server->count > 0;
}

static const cbm_http_workspace_t *authenticate(const http_server_t *server, const char *header) {
    if (strncmp(header, "Bearer ", sizeof("Bearer ") - SKIP_ONE) != 0) {
        return NULL;
    }
    const char *token = header + sizeof("Bearer ") - SKIP_ONE;
    size_t n = strlen(token);
    for (size_t i = 0; i < server->count; i++) {
        const cbm_http_workspace_t *space = &server->roots[i];
        if (n != strlen(space->token)) {
            continue;
        }
        volatile unsigned diff = 0;
        for (size_t j = 0; j < n; j++) {
            diff |= (unsigned char)token[j] ^ (unsigned char)space->token[j];
        }
        if (!diff) {
            return space;
        }
    }
    return NULL;
}

static void empty(cbm_http_conn_t *conn, int status) {
    const char *headers = NULL;
    if (status == HTTP_UNAUTHORIZED) {
        headers = "WWW-Authenticate: Bearer\r\n";
    } else if (status == HTTP_METHOD_NOT_ALLOWED) {
        headers = "Allow: POST, DELETE\r\n";
    }
    cbm_http_reply_buf(conn, status, headers, NULL, 0);
}

static void reply(cbm_http_conn_t *conn, yyjson_val *id, const char *result, const char *error) {
    cbm_jsonrpc_response_t response = {
        .id = yyjson_get_sint(id),
        .id_str = yyjson_get_str(id),
        .result_json = result,
        .error_json = error,
    };
    char *json = cbm_jsonrpc_format_response(&response);
    if (json) {
        cbm_http_reply_buf(conn, HTTP_OK, JSON_HEADERS, json, strlen(json));
        cbm_http_result_free(json);
    } else {
        empty(conn, HTTP_INTERNAL_ERROR);
    }
}

static void close_client(cbm_daemon_runtime_client_t *client) {
    if (client) {
        (void)cbm_daemon_runtime_client_close(client, HTTP_CLOSE_MS);
    }
}

static cbm_daemon_runtime_client_t *connect_client(http_server_t *server,
                                                   const cbm_http_workspace_t *space) {
    cbm_daemon_bootstrap_result_t result = {0};
    cbm_mutex_lock(&server->starting);
    bool connected =
        !atomic_load(server->stop) &&
        cbm_daemon_bootstrap_execute(server->bootstrap, &result) == CBM_DAEMON_BOOTSTRAP_CONNECTED;
    cbm_mutex_unlock(&server->starting);
    if (!connected || !result.client) {
        return NULL;
    }
    cbm_mcp_tool_profile_t profile =
        space->readonly ? CBM_MCP_TOOL_PROFILE_ANALYSIS : CBM_MCP_TOOL_PROFILE_ALL;
    if (cbm_daemon_application_client_set_checkout(result.client, space->root, profile,
                                                   server->bootstrap->startup_timeout_ms) !=
        CBM_DAEMON_RUNTIME_APPLICATION_OK) {
        close_client(result.client);
        return NULL;
    }
    return result.client;
}

static char *initial_response(http_session_t *session, const char *request, uint32_t timeout) {
    uint8_t *response = NULL;
    uint32_t length = 0;
    cbm_daemon_runtime_application_status_t status =
        cbm_daemon_application_client_mcp(session->client, request, &response, &length, timeout);
    yyjson_doc *source = status == CBM_DAEMON_RUNTIME_APPLICATION_OK && response
                             ? yyjson_read((const char *)response, length, 0)
                             : NULL;
    cbm_http_result_free(response);
    yyjson_mut_doc *doc = source ? yyjson_doc_mut_copy(source, NULL) : NULL;
    yyjson_doc_free(source);
    if (!doc) {
        return NULL;
    }
    yyjson_mut_val *result = yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "result");
    const char *version = yyjson_mut_get_str(yyjson_mut_obj_get(result, "protocolVersion"));
    char *json = NULL;
    if (version && strlen(version) < sizeof(session->version)) {
        memcpy(session->version, version, strlen(version) + SKIP_ONE);
        yyjson_mut_obj_remove_key(yyjson_mut_obj_get(result, "capabilities"), "prompts");
        yyjson_mut_obj_remove_key(result, "instructions");
        yyjson_mut_obj_add_str(
            doc, result, "instructions",
            "This connection is bound to one checkout. Omit project and repo_path. "
            "Only the tools returned by tools/list are available.");
        json = yyjson_mut_write(doc, 0, NULL);
    }
    yyjson_mut_doc_free(doc);
    return json;
}

static http_session_t *reserve_session(http_server_t *server, const cbm_http_workspace_t *space) {
    cbm_mutex_lock(&server->lock);
    http_session_t *slot = NULL;
    for (size_t i = 0; i < HTTP_SESSIONS && !atomic_load(server->stop); i++) {
        if (!server->sessions[i].space) {
            slot = &server->sessions[i];
            slot->space = space;
            break;
        }
    }
    cbm_mutex_unlock(&server->lock);
    return slot;
}

static void initialize(http_worker_t *worker, const cbm_http_workspace_t *space, const char *body) {
    http_server_t *server = worker->server;
    unsigned char bytes[CBM_SZ_32];
    if (!cbm_http_workspace_current(space) || !cbm_secure_random(bytes, sizeof(bytes))) {
        empty(worker->conn, HTTP_UNAVAILABLE);
        return;
    }
    http_session_t *slot = reserve_session(server, space);
    if (!slot) {
        empty(worker->conn, HTTP_UNAVAILABLE);
        return;
    }
    http_session_t session = {.space = space, .client = connect_client(server, space)};
    const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(bytes); i++) {
        session.id[PAIR_LEN * i] = hex[bytes[i] >> HTTP_HEX_SHIFT];
        session.id[(PAIR_LEN * i) + SKIP_ONE] = hex[bytes[i] & HTTP_HEX_MASK];
    }
    char *json = session.client
                     ? initial_response(&session, body, server->bootstrap->startup_timeout_ms)
                     : NULL;
    cbm_mutex_lock(&server->lock);
    session.touched = cbm_now_ms();
    bool ready = json && !atomic_load(server->stop);
    *slot = ready ? session : (http_session_t){0};
    cbm_mutex_unlock(&server->lock);
    if (!ready) {
        close_client(session.client);
        empty(worker->conn, HTTP_UNAVAILABLE);
    } else {
        char headers[CBM_SZ_256];
        (void)snprintf(headers, sizeof(headers), JSON_HEADERS "Mcp-Session-Id: %s\r\n", session.id);
        cbm_http_reply_buf(worker->conn, HTTP_OK, headers, json, strlen(json));
    }
    cbm_http_result_free(json);
}

static void cancel_session(const http_session_t *s) {
    if (s->token) {
        (void)cbm_daemon_runtime_client_application_cancel(s->client, s->token);
    }
}

static cbm_daemon_runtime_client_t *retire(http_session_t *s) {
    s->closing = true;
    if (s->active) {
        cancel_session(s);
        return NULL;
    }
    cbm_daemon_runtime_client_t *client = s->client;
    *s = (http_session_t){0};
    return client;
}

static http_session_t *lookup(http_server_t *server, const cbm_http_workspace_t *space,
                              const cbm_http_req_t *req) {
    for (size_t i = 0; i < HTTP_SESSIONS; i++) {
        http_session_t *s = &server->sessions[i];
        if (s->client && s->space == space && !s->closing && strcmp(s->id, req->mcp_session) == 0) {
            return s;
        }
    }
    return NULL;
}

static http_session_t *acquire(http_worker_t *worker, const cbm_http_workspace_t *space,
                               const cbm_http_req_t *req, yyjson_val *id, bool forward) {
    http_server_t *server = worker->server;
    uint64_t start = cbm_now_ms();
    bool deleting = strcmp(req->method, "DELETE") == 0;
    while (!atomic_load(server->stop) && cbm_now_ms() - start < HTTP_CLOSE_MS) {
        cbm_mutex_lock(&server->lock);
        http_session_t *s = lookup(server, space, req);
        int status = 0;
        cbm_daemon_runtime_client_t *close = NULL;
        if (!s) {
            status = req->mcp_session[0] ? HTTP_NOT_FOUND : HTTP_BAD_REQUEST;
        } else if (req->mcp_version[0] && strcmp(req->mcp_version, s->version) != 0) {
            status = HTTP_BAD_REQUEST;
        } else if (deleting) {
            close = retire(s);
            status = HTTP_NO_CONTENT;
        } else if (!id) {
            if (s->active &&
                cbm_daemon_frontend_cancellation_matches_request(
                    req->body, yyjson_get_sint(s->active), yyjson_get_str(s->active))) {
                cancel_session(s);
            }
            s->touched = cbm_now_ms();
            status = HTTP_ACCEPTED;
        } else if (!s->active) {
            if (!forward ||
                cbm_daemon_runtime_client_application_token_reserve(s->client, &s->token)) {
                s->active = id;
                cbm_mutex_unlock(&server->lock);
                return s;
            }
            close = retire(s);
            status = HTTP_NOT_FOUND;
        }
        cbm_mutex_unlock(&server->lock);
        if (status) {
            close_client(close);
            empty(worker->conn, status);
            return NULL;
        }
        cbm_usleep(HTTP_RETRY_US);
    }
    empty(worker->conn, HTTP_UNAVAILABLE);
    return NULL;
}

static void release_session(http_server_t *server, http_session_t *s, bool failed) {
    cbm_mutex_lock(&server->lock);
    s->active = NULL;
    s->token = 0;
    s->touched = cbm_now_ms();
    cbm_daemon_runtime_client_t *close = (s->closing || failed) ? retire(s) : NULL;
    cbm_mutex_unlock(&server->lock);
    close_client(close);
}

static void call_tool(http_worker_t *worker, http_session_t *s, const char *message) {
    uint8_t *response = NULL;
    uint32_t length = 0;
    bool sent = false;
    cbm_daemon_runtime_application_status_t status = cbm_daemon_application_client_mcp_tagged(
        s->client, s->token, message, &response, &length, &sent, HTTP_REQUEST_MS);
    bool cancelled = status == CBM_DAEMON_RUNTIME_APPLICATION_CANCELLED;
    bool ok = status == CBM_DAEMON_RUNTIME_APPLICATION_OK && response && length;
    yyjson_val *id = s->active;
    release_session(worker->server, s, !ok && !cancelled);
    if (ok) {
        cbm_http_reply_buf(worker->conn, HTTP_OK, JSON_HEADERS, response, length);
    } else if (cancelled) {
        char error[CBM_SZ_512];
        (void)snprintf(error, sizeof(error), "{\"code\":-32800,\"message\":\"%s\"}",
                       cbm_daemon_frontend_cancelled_error_message(message));
        reply(worker->conn, id, NULL, error);
    } else if (sent) {
        reply(worker->conn, id, NULL,
              "{\"code\":-32603,\"message\":\"Daemon disconnected. Verify the result before "
              "retrying.\"}");
    } else {
        empty(worker->conn, HTTP_NOT_FOUND);
    }
    cbm_http_result_free(response);
}

static bool valid_message(yyjson_val *root) {
    yyjson_val *id = yyjson_obj_get(root, "id");
    yyjson_val *params = yyjson_obj_get(root, "params");
    yyjson_val *args = yyjson_obj_get(params, "arguments");
    const char *method = yyjson_get_str(yyjson_obj_get(root, "method"));
    bool notification =
        method && strncmp(method, "notifications/", sizeof("notifications/") - SKIP_ONE) == 0;
    return cbm_http_valid_object(root) && method && *method &&
           yyjson_equals_str(yyjson_obj_get(root, "jsonrpc"), "2.0") &&
           (notification ? !id : (yyjson_is_str(id) || yyjson_is_int(id))) &&
           (!params || cbm_http_valid_object(params)) && (!args || cbm_http_valid_object(args));
}

static void dispatch(http_worker_t *worker, const cbm_http_workspace_t *space,
                     const cbm_http_req_t *req, yyjson_doc *doc) {
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!valid_message(root)) {
        empty(worker->conn, HTTP_BAD_REQUEST);
        return;
    }
    const char *method = yyjson_get_str(yyjson_obj_get(root, "method"));
    yyjson_val *id = yyjson_obj_get(root, "id");
    if (strcmp(method, "initialize") == 0) {
        if (req->mcp_session[0]) {
            empty(worker->conn, HTTP_BAD_REQUEST);
        } else {
            initialize(worker, space, req->body);
        }
        return;
    }
    bool tool = strcmp(method, "tools/call") == 0;
    char *message = tool ? cbm_http_workspace_call(space, doc) : NULL;
    http_session_t *s = acquire(worker, space, req, id, message != NULL);
    if (s && message) {
        call_tool(worker, s, message);
    } else if (s) {
        release_session(worker->server, s, false);
        if (tool) {
            reply(worker->conn, id, NULL,
                  "{\"code\":-32602,\"message\":\"Tool or arguments unavailable for this "
                  "checkout.\"}");
        } else if (strcmp(method, "tools/list") == 0) {
            char *tools = cbm_http_workspace_tools(space);
            if (tools) {
                reply(worker->conn, id, tools, NULL);
            } else {
                empty(worker->conn, HTTP_INTERNAL_ERROR);
            }
            cbm_http_result_free(tools);
        } else if (strcmp(method, "ping") == 0) {
            reply(worker->conn, id, "{}", NULL);
        } else if (strcmp(method, "resources/list") == 0) {
            reply(worker->conn, id, "{\"resources\":[]}", NULL);
        } else if (strcmp(method, "resources/templates/list") == 0) {
            reply(worker->conn, id, "{\"resourceTemplates\":[]}", NULL);
        } else if (strcmp(method, "prompts/list") == 0) {
            reply(worker->conn, id, "{\"prompts\":[]}", NULL);
        } else {
            reply(worker->conn, id, NULL, "{\"code\":-32601,\"message\":\"Method not found\"}");
        }
    }
    cbm_http_result_free(message);
}

static void handle(http_worker_t *worker, const cbm_http_req_t *req) {
    http_server_t *server = worker->server;
    char host[CBM_SZ_32];
    char local[CBM_SZ_32];
    (void)snprintf(host, sizeof(host), "127.0.0.1:%d", server->port);
    (void)snprintf(local, sizeof(local), "localhost:%d", server->port);
    const cbm_http_workspace_t *space = authenticate(server, req->authorization);
    if (strcmp(req->path, "/mcp") != 0 || req->query[0]) {
        empty(worker->conn, HTTP_NOT_FOUND);
    } else if (req->origin_present ||
               (strcmp(req->host, host) != 0 && strcmp(req->host, local) != 0)) {
        empty(worker->conn, HTTP_FORBIDDEN);
    } else if (!space) {
        empty(worker->conn, HTTP_UNAUTHORIZED);
    } else if (strcmp(req->method, "DELETE") == 0) {
        (void)acquire(worker, space, req, NULL, false);
    } else if (strcmp(req->method, "POST") != 0) {
        empty(worker->conn, HTTP_METHOD_NOT_ALLOWED);
    } else if (strcmp(req->content_type, "application/json") != 0 &&
               strncmp(req->content_type, "application/json;",
                       sizeof("application/json;") - SKIP_ONE) != 0) {
        empty(worker->conn, HTTP_UNSUPPORTED_MEDIA);
    } else if (!req->body || strlen(req->body) != req->body_len) {
        empty(worker->conn, HTTP_BAD_REQUEST);
    } else {
        yyjson_doc *doc = yyjson_read(req->body, req->body_len, 0);
        if (!doc) {
            empty(worker->conn, HTTP_BAD_REQUEST);
        } else {
            dispatch(worker, space, req, doc);
            yyjson_doc_free(doc);
        }
    }
}

static void *serve(void *arg) {
    http_worker_t *worker = arg;
    cbm_http_req_t req = {0};
    int status = cbm_httpd_read_request(worker->conn, &req);
    if (!status) {
        handle(worker, &req);
    } else if (status > 0) {
        empty(worker->conn, status);
    }
    cbm_http_req_free(&req);
    cbm_httpd_conn_close(worker->conn);
    atomic_store(&worker->done, true);
    return NULL;
}

static bool reap(http_server_t *server, bool shutdown) {
    cbm_daemon_runtime_client_t *closing[HTTP_SESSIONS];
    size_t count = 0;
    bool active = false;
    cbm_mutex_lock(&server->lock);
    uint64_t now = cbm_now_ms();
    for (size_t i = 0; i < HTTP_SESSIONS; i++) {
        http_session_t *s = &server->sessions[i];
        if (s->client && (shutdown || (!s->active && now - s->touched >= server->session_ms))) {
            closing[count++] = retire(s);
        }
        active = active || s->space != NULL;
    }
    cbm_mutex_unlock(&server->lock);
    for (size_t i = 0; i < count; i++) {
        close_client(closing[i]);
    }
    return active;
}

static http_worker_t *available_worker(http_worker_t *workers) {
    http_worker_t *slot = NULL;
    for (size_t i = 0; i < HTTP_WORKERS; i++) {
        http_worker_t *w = &workers[i];
        if (w->running && atomic_load(&w->done)) {
            if (cbm_thread_join(&w->thread)) {
                _Exit(EXIT_FAILURE);
            }
            w->running = false;
        }
        if (!w->running) {
            slot = w;
        }
    }
    return slot;
}

static void run_listener(http_server_t *server, cbm_httpd_t *listener) {
    http_worker_t workers[HTTP_WORKERS] = {0};
    uint64_t last = cbm_now_ms();
    while (!atomic_load(server->stop)) {
        http_worker_t *slot = available_worker(workers);
        if (reap(server, false)) {
            last = cbm_now_ms();
        } else if (server->idle_ms && cbm_now_ms() - last >= server->idle_ms) {
            break;
        }
        cbm_http_conn_t *conn = cbm_httpd_accept_independent(listener, HTTP_POLL_MS);
        if (!conn) {
            continue;
        }
        if (slot) {
            slot->conn = conn;
            slot->server = server;
            atomic_init(&slot->done, false);
            if (!cbm_thread_create(&slot->thread, 0, serve, slot)) {
                slot->running = true;
                continue;
            }
            slot->conn = NULL;
        }
        empty(conn, HTTP_UNAVAILABLE);
        cbm_httpd_conn_close(conn);
    }
    atomic_store(server->stop, 1);
    (void)reap(server, true);
    for (size_t i = 0; i < HTTP_WORKERS; i++) {
        if (workers[i].running && cbm_thread_join(&workers[i].thread)) {
            _Exit(EXIT_FAILURE);
        }
    }
}

static bool stop_listener(void *context) {
    atomic_int *stop = context;
    atomic_store(stop, 1);
    return true;
}

int cbm_http_mcp_run(int argc, char **argv, const cbm_daemon_bootstrap_config_t *bootstrap,
                     cbm_version_cohort_manager_t *manager, atomic_int *stop) {
    http_server_t *server = cbm_calloc(CBM_MEM_CLASS_OTHER, sizeof(*server));
    if (!server || !parse_options(server, argc, argv)) {
        (void)fprintf(stderr, "Invalid MCP HTTP configuration. Specify a port and unique bearer "
                              "environment variables for existing checkouts.\n");
        cbm_free(CBM_MEM_CLASS_OTHER, server);
        return EXIT_FAILURE;
    }
    cbm_httpd_t *listener = cbm_httpd_listen(server->port);
    if (!listener) {
        (void)fprintf(stderr, "Cannot bind MCP HTTP loopback port.\n");
        cbm_free(CBM_MEM_CLASS_OTHER, server);
        return EXIT_FAILURE;
    }
    server->stop = stop;
    server->bootstrap = bootstrap;
    server->port = cbm_httpd_port(listener);
    cbm_mutex_init(&server->lock);
    cbm_mutex_init(&server->starting);
    cbm_daemon_maintenance_monitor_t *monitor = cbm_daemon_maintenance_monitor_start(
        manager, stop_listener, stop, EXIT_FAILURE, "MCP HTTP");
    bool ok = monitor != NULL;
    if (monitor) {
        (void)printf("http://127.0.0.1:%d/mcp\n", server->port);
        (void)fflush(stdout);
        run_listener(server, listener);
        ok = cbm_daemon_maintenance_monitor_stop(&monitor);
    }
    ok = cbm_httpd_close(listener) && ok;
    cbm_mutex_destroy(&server->starting);
    cbm_mutex_destroy(&server->lock);
    cbm_free(CBM_MEM_CLASS_OTHER, server);
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
