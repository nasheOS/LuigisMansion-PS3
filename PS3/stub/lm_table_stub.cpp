// Link-only stand-in for the recompiled game's tables (Builds/gen/lm_table.cpp, produced by
// Tools/recomp/ppc_recomp.py from the user's own main.dol). Used when Builds/gen is absent so
// the SELF still links and boots to the "main.dol missing / no code" fatal instead of not
// building at all. The real build (PS3/README.md) generates the tables and links those.
#include "../../Source/runtime/ppc_ctx.h"

const FuncEntry g_funcTable[] = {{0, 0}};
const u32 g_funcCount = 0;
const SymEntry g_symTable[] = {{"?", 0}};
const u32 g_symCount = 0;
const SymEntry g_hookTable[] = {{0, 0}};
const u32 g_hookCount = 0;
const LocalizedEntry g_localized[] = {{0, 0, 0}};
const u32 g_localizedCount = 0;
