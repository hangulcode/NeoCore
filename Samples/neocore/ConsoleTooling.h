#pragma once

#include <string>
#include <cstddef>
#include <cstdio>

namespace NeoCore { struct CompileOptions; }

#ifdef _WIN32
std::string ConsoleCanonicalFromFile(std::FILE* file, const std::string& path, bool lowercasePaths);
#endif
void ConfigureConsoleModules(NeoCore::CompileOptions& options, const std::string& library);
int RunNeoCoreDebugAdapter(bool lowercasePaths);
int RunNeoCoreLanguageServer(const std::string& hostSchema, const std::string& hostImplementation,
    const std::string& resourceRoot, std::size_t diagnosticLimit, bool lowercasePaths, const std::string& libraryPath);
