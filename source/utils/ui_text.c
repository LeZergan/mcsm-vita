#include "utils/ui_text.h"
#include "utils/boot_settings.h"
#include <stddef.h>
#include <string.h>

typedef struct { const char *en; const char *local[6]; } McsmUiText;
#include "utils/ui_text_table.h"

static const char *lookup(const char *english, unsigned language) {
    if (!english || !language || language > 6) return english;
    size_t low = 0, high = sizeof(k_ui_text) / sizeof(k_ui_text[0]);
    while (low < high) {
        const size_t mid = low + (high - low) / 2;
        const int order = strcmp(k_ui_text[mid].en, english);
        if (!order) {
            const char *text = k_ui_text[mid].local[language - 1];
            return text ? text : english;
        }
        if (order < 0) low = mid + 1;
        else high = mid;
    }
    return english;
}
const char *mcsm_tr(const char *english) {
    return lookup(english, mcsm_ui_language());
}
