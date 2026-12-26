#pragma once

#include <string>
#include <cstddef>

namespace NeoCore { struct CompileOptions; }

std::string ConsoleFullPath(const std::string& path);
void ConfigureConsoleModules(NeoCore::CompileOptions& options, const std::string& library);
int RunNeoCoreDebugAdapter(bool lowercasePaths);
int RunNeoCoreLanguageServer(const std::string& hostSchema, const std::string& hostImplementation,
    const std::string& resourceRoot, std::size_t diagnosticLimit, bool lowercasePaths, const std::string& libraryPath);
