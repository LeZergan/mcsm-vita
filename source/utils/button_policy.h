/* Loader-authored Lua only. The Vita has one pair of shoulder buttons and the
 * game was written for two. L and R arrive as L1 and R1; the game wants L2/R2 in
 * exactly two places where L1/R1 mean something else or nothing:
 *
 *  - Crafting in Episodes 4 to 8: R2 crafts, R1 turns the recipe pages. The game
 *    shows its "craft" prompt only while the table holds a finished recipe, so R
 *    crafts while that prompt is up and turns pages the rest of the time.
 *  - The statistics menu: L2/R2 change the episode, and its own L1/R1 handlers
 *    are empty. No other menu listens to L2/R2.
 *
 * The scripts are loaded again with each episode, so this runs before every input
 * map is switched on; a function that is wrapped already is left alone. */
#ifndef MCSM_BUTTON_POLICY_H
#define MCSM_BUTTON_POLICY_H
static const char mcsm_button_policy[] =
"local g = _G\n"
"rawset(g, '__mcsm_buttons', function()\n"
"  local page = rawget(g, 'Crafting_OnRightBumper')\n"
"  if page and rawget(g, 'Crafting_OnRightTrigger') and page ~= rawget(g, '__mcsm_craft') then\n"
"    local function craft(...)\n"
"      local prompt = AgentFind('ui_crafting_promptConfirm')\n"
"      if prompt and not AgentIsHidden(prompt) then return Crafting_OnRightTrigger(...) end\n"
"      return page(...)\n"
"    end\n"
"    rawset(g, '__mcsm_craft', craft)\n"
"    rawset(g, 'Crafting_OnRightBumper', craft)\n"
"  end\n"
"  for bumper, trigger in pairs({WidgetInputHandler_OnL = 'WidgetInputHandler_OnLT',\n"
"                                WidgetInputHandler_OnR = 'WidgetInputHandler_OnRT'}) do\n"
"    local old = rawget(g, bumper)\n"
"    if old and rawget(g, trigger) and old ~= rawget(g, '__mcsm_' .. bumper) then\n"
"      local function both(...)\n"
"        old(...)\n"
"        return g[trigger](...)\n"
"      end\n"
"      rawset(g, '__mcsm_' .. bumper, both)\n"
"      rawset(g, bumper, both)\n"
"    end\n"
"  end\n"
"end)\n"
"__mcsm_buttons()\n";
#endif
