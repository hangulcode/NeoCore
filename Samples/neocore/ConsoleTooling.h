#pragma once

#include <string>
#include <cstddef>
#include <cstdio>

namespace NeoCore { struct Error; struct ModuleSource; }

#ifdef _WIN32
std::string ConsoleCanonicalFromFile(std::FILE* file, const std::string& path);
#endif
bool LoadConsoleModule(const std::string& name, const std::string& importer,
    NeoCore::ModuleSource& result, NeoCore::Error& error);

std::string ConsoleModuleSourceName(std::string path);
std::string ConsoleModuleCacheKey(const std::string& name, const std::string& importer);
int RunNeoCoreDebugAdapter();
int RunNeoCoreLanguageServer(const std::string& hostSchema = "", const std::string& hostImplementation = "",
    const std::string& resourceRoot = "", std::size_t diagnosticLimit = 100);
