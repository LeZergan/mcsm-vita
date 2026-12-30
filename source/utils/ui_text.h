#ifndef MCSM_UI_TEXT_H
#define MCSM_UI_TEXT_H
/* r320: the loader's own texts in the game's languages. The English text in the
 * C source is the key; tools/ui_text_table.py holds the translations and makes
 * ui_text_table.h. A text without a row is shown in English.
 *
 * Language: the game language once the startup options are loaded, before that
 * the Vita's system language (0 en, 1 fr, 2 de, 3 es, 4 pt, 5 ru, 6 zh). */
unsigned mcsm_ui_language(void);
/* Every screen and system dialog supports every game language. */
const char *mcsm_tr(const char *english);
#endif
