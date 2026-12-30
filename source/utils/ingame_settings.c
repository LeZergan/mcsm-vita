/* Settings now exist only in the synchronous pre-game launcher. Retire our exact old bootstrap;
 * preserve an unrelated user-authored resource descriptor at the same path. */
#include "utils/ingame_settings.h"
#include "utils/utils.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#define DESCRIPTION DATA_PATH "assets/runtime/assets/_resdesc_00_MCSMVitaSettings.lua"
void mcsm_ingame_settings_prepare(void) {
    static const char old[]="-- Loader-owned native settings extension.\n"
        "ResourceExists(\"__MCSM_VITA_SETTINGS_BOOTSTRAP__\")\n";
    char bytes[sizeof(old)];FILE *f=fopen(DESCRIPTION,"rb");if(!f)return;
    int ours=fread(bytes,1,sizeof(old)-1,f)==sizeof(old)-1 && fgetc(f)==EOF &&
        !ferror(f) && !memcmp(bytes,old,sizeof(old)-1);
    fclose(f);if(ours)(void)remove(DESCRIPTION);
}
