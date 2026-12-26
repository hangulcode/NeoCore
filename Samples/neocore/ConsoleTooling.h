#pragma once

#include <string>
#include <cstddef>
#include <memory>

namespace NeoCore { struct CompileOptions; }
class ConsoleHost;

struct ConsoleHostSettings
{
    std::string schema, implementation, resourceRoot;
};

bool PrepareConsoleHost(const ConsoleHostSettings& settings, const std::string& outputRoot,
    NeoCore::CompileOptions& options, std::unique_ptr<ConsoleHost>& host,
    std::string& path, std::string& source, std::string& error);

std::string ConsoleFullPath(const std::string& path);
void ConfigureConsoleModules(NeoCore::CompileOptions& options, const std::string& library);
int RunNeoCoreDebugAdapter(const ConsoleHostSettings& host, bool lowercasePaths);
int RunNeoCoreLanguageServer(const std::string& hostSchema, const std::string& hostImplementation,
    const std::string& resourceRoot, std::size_t diagnosticLimit, bool lowercasePaths, const std::string& libraryPath);
