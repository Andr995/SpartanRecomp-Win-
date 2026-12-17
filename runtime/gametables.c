/* Compiled together with the generated lifted.c / ktable.c / libstubs.c (into lifted.dylib / lifted.dll, or into the program in the developer build). */
#include "gametables.h"
#if defined(_WIN32) && !defined(STW_STATIC)
#define STW_EXPORT __declspec(dllexport)
#else
#define STW_EXPORT
#endif
#ifdef _WIN32
__thread uint64_t rt_poll_count;
#endif
extern const KExport KEXPORTS[];
extern const LibStub LIBSTUBS[];
void call_ind(CPU *c, uint32_t target);
STW_EXPORT const StwGameTables stw_game_tables = { STW_TABLES_ABI, KEXPORTS, LIBSTUBS, 0, call_ind };
/* nfuncs is only informational; filled lazily so this file does not need the generated FUNCS table */
STW_EXPORT int stw_game_nfuncs_fn(void) { extern const int NFUNCS; return NFUNCS; }
