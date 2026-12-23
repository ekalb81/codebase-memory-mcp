#ifndef CBM_HTTP_WORKSPACE_H
#define CBM_HTTP_WORKSPACE_H

#include "foundation/constants.h"
#include "foundation/platform.h"

#include <yyjson/yyjson.h>

typedef struct {
    char root[CBM_SZ_4K];
    char project[CBM_SZ_256];
    char token[CBM_SZ_256];
    bool readonly;
} cbm_http_workspace_t;

static inline void cbm_http_result_free(void *result) {
    safe_free_impl(&result);
}

bool cbm_http_workspace_open(cbm_http_workspace_t *space, const char *spec, bool readonly);
bool cbm_http_workspace_current(const cbm_http_workspace_t *space);
bool cbm_http_valid_object(yyjson_val *object);
char *cbm_http_workspace_call(const cbm_http_workspace_t *space, yyjson_doc *request);
char *cbm_http_workspace_tools(const cbm_http_workspace_t *space);

#endif
