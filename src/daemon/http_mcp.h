#ifndef CBM_HTTP_MCP_H
#define CBM_HTTP_MCP_H

#include "daemon/bootstrap.h"
#include "daemon/version_cohort.h"

#include <stdatomic.h>

int cbm_http_mcp_run(int argc, char **argv, const cbm_daemon_bootstrap_config_t *bootstrap,
                     cbm_version_cohort_manager_t *manager, atomic_int *stop);

#endif
