#include "material_budget.h"
#include "logger.h"
#include <kubridge/kubridge.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

/* Authored material selection is retained. The prior feature stripping removed
 * normal/specular/environment/subsurface detail from otherwise valid materials.
 * Only the unsupported depth-dependent DOF branch stays disabled. */
static uint32_t *const *render_configuration;
static atomic_uint dof_disabled;
static unsigned budget_feature(unsigned feature) {
    if(feature==3u)return 0;
    const uint32_t *configuration=*render_configuration;
    if(!configuration || feature==UINT32_MAX)return 0;
    unsigned word=feature>>5u,bit=feature&31u,quality=configuration[26];
    return ((configuration[word+quality]>>bit)&1u)&
           (((configuration[word+2u]>>bit)&1u)^1u);
}

static uintptr_t checked(so_module *module,const char *name,uintptr_t offset,unsigned bytes,uint32_t expected) {
    uintptr_t p=so_symbol(module,name);
    if(p-module->text_base!=offset || !so_text_range_valid(module,p,bytes))return 0;
    uint32_t hash=2166136261u;const unsigned char *raw=(const unsigned char *)p;
    for(unsigned i=0;i<bytes;++i)hash=(hash^raw[i])*16777619u;
    return hash==expected?p:0;
}
void mcsm_material_budget_patch(so_module *module) {
    if(!module)return;
    if(!atomic_load_explicit(&dof_disabled,memory_order_relaxed)) {
        uintptr_t feature=checked(module,"_ZN19RenderConfiguration11TestFeatureE17RenderFeatureType",0xaa9ef8,84,0xe43edb66);
        if(feature) {
            render_configuration=(void *)(module->text_base+0x106b758u);
            (void)hook_addr(feature,(uintptr_t)budget_feature);
            kuKernelFlushCaches((void *)feature,8);
            atomic_store_explicit(&dof_disabled,1,memory_order_release);
            _log_print(LT_INFO,"POST_BUDGET: native DOF feature disabled; tone/color and other native feature results retained");
        }
    }

}
unsigned mcsm_post_dof_disabled(void) {
    return atomic_load_explicit(&dof_disabled,memory_order_relaxed);
}
void mcsm_material_budget_snapshot(unsigned values[5]) {
    memset(values,0,5*sizeof(*values)); /* no material substitution installed */
}
