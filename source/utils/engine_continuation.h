#ifndef MCSM_ENGINE_CONTINUATION_H
#define MCSM_ENGINE_CONTINUATION_H

#include <so_util/so_util.h>

/* Startup only. Unsupported instructions leave the original continuation path. */
uintptr_t mcsm_engine_continuation(so_module *mod, const so_hook *hook,
                                  const char *symbol);
void mcsm_engine_continuation_report(void);

#endif
