#pragma once
#include <windows.h>

#include <string>
#include <unordered_map>
#include <vector>

namespace SymbolResolver {

// Resolve undecorated symbol names in `module` to virtual addresses in current process.
// Uses %USERPROFILE%\.lixing\TaskbarLabelPicker\symbols\ cache, and downloads PDB on demand
// from Microsoft Symbol Server via WinHTTP + system dbghelp.dll, then deletes the temporary PDB.
bool ResolveModuleSymbols(HMODULE module,
                          const std::vector<std::wstring>& symbolNames,
                          std::unordered_map<std::wstring, void*>& outAddresses);

}  // namespace SymbolResolver
