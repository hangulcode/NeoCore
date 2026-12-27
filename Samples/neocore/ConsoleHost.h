#pragma once

#include "NeoCoreHost.h"
#include "NeoCoreHostSchemaIO.h"
#include "NeoCoreScriptHost.h"
#include "ConsoleOutputRoot.h"
#include <map>

class ConsoleHost
{
public:
    ConsoleHost(const NeoCore::HostSchemaDocument& document, NeoCore::ModuleSource implementation,
        const std::string& resourceRoot, bool lowercasePaths, const std::string& outputRoot = "");
    bool BindTarget(NeoCore::Program& program, NeoCore::Error& error, NeoCore::Instance* instance = nullptr);
    const NeoCore::HostBindings& Bindings() const { return *bindings_; }
    const NeoCore::HostSchema& Schema() const { return schema_; }
    std::shared_ptr<const NeoCore::ScriptHostCompileConfig> Config() const { return config_; }
private:
    struct Object { NeoCore::TypeId type; };
    NeoCore::HostSchema schema_;
    std::unique_ptr<NeoCore::HostBindings> bindings_;
    std::shared_ptr<NeoCore::ScriptHostCompileConfig> config_;
    std::map<std::uint64_t, Object> objects_;
    std::uint64_t nextId_ = 1;
    std::string resourceRoot_, fileError_;
    std::unique_ptr<ConsoleOutputRoot> outputRoot_;
    NeoCore::ObjectHandle NewObject(NeoCore::TypeId type);
    static void* Resolve(void* context, NeoCore::TypeId type, NeoCore::ObjectHandle object);
};
