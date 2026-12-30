#ifndef MCSM_JOB_DISPATCH_H
#define MCSM_JOB_DISPATCH_H
#include <so_util/so_util.h>
void mcsm_job_dispatch_patch(so_module *engine);
void mcsm_job_pool_patch(so_module *engine);
/* installed, batched dispatches, kernel calls avoided, bulk failures */
void mcsm_job_dispatch_snapshot(unsigned values[4]);
#endif
