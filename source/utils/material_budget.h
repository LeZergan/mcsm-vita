#ifndef MCSM_MATERIAL_BUDGET_H
#define MCSM_MATERIAL_BUDGET_H
#include <so_util/so_util.h>
void mcsm_material_budget_patch(so_module *engine);
void mcsm_material_budget_snapshot(unsigned values[5]);
unsigned mcsm_post_dof_disabled(void);
#endif
