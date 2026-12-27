#include "ConsoleHost.h"
#include "NeoCoreOptions.h"
#include "NeoCoreConsoleAccess.h"
#include "NeoCoreTextFile.h"
#include <algorithm>
#include <stdexcept>
#include <utility>

namespace
{
void Require(bool success, const std::string& message)
{ if (!success) throw std::runtime_error(message.empty()?"cannot build console host schema":message); }
}

NeoCore::ObjectHandle ConsoleHost::NewObject(NeoCore::TypeId type)
{
    if (nextId_ == 0) throw std::runtime_error("console object ID space exhausted");
    const std::uint64_t id = nextId_++;
    objects_.emplace(id,Object{type});
    return NeoCore::ObjectHandle(id);
}
void* ConsoleHost::Resolve(void* context, NeoCore::TypeId type, NeoCore::ObjectHandle object)
{
    ConsoleHost& host = *static_cast<ConsoleHost*>(context);
    const auto found = host.objects_.find(object.value);
    return found != host.objects_.end() && host.schema_.Types().IsNativeSubtype(found->second.type, type) ? &found->second : nullptr;
}

ConsoleHost::ConsoleHost(const NeoCore::HostSchemaDocument& document, NeoCore::ModuleSource implementation,
    const std::string& resourceRoot, bool lowercasePaths, const std::string& outputRoot) : schema_(document.schema), resourceRoot_(resourceRoot)
{
    using namespace NeoCore;
    const std::vector<HostGlobal> globals = schema_.Globals();
    std::vector<TypeId> objects;
    for (const auto& named:schema_.Types().NamedTypes())
        if (schema_.Types().Get(named.second).kind==TypeKind::Native) objects.push_back(named.second);
    std::map<HostBindingId,HostFunction> functions;
    if (!implementation.sourceName.empty())
    {
        if (!outputRoot.empty()) outputRoot_.reset(new ConsoleOutputRoot(outputRoot));
        Require(!schema_.FindGlobal("Headless") && schema_.Types().LookupNamed("Headless")==InvalidType,
            "host schema already contains the console implementation API name 'Headless'");
        const TypeId api = schema_.AddObject("HeadlessApi"); Require(api!=InvalidType,schema_.LastError());
        Require(schema_.AddGlobal("Headless",api),schema_.LastError());
        config_.reset(new ScriptHostCompileConfig()); config_->apiGlobal="Headless";
        const std::string allowed = NormalizeSourcePath(implementation.sourceName, lowercasePaths);
        config_->implementation = std::move(implementation);
        config_->allowsSource = [allowed, lowercasePaths](const std::string& source) {
            return NormalizeSourcePath(source, lowercasePaths) == allowed;
        };
        config_->apiType = api;
        config_->PrepareMembers(schema_);
        for (TypeId type:objects)
        {
            const std::string name=schema_.Types().DisplayName(type);
            const HostBindingId create=schema_.AddMethod(api,"New_"+name,type,{}); Require(create!=0,schema_.LastError());
            functions[create]=[this,type](HostCall& call){call.ReturnObject(NewObject(type));return true;};
            const HostBindingId id=schema_.AddMethod(api,"Id_"+name,schema_.Types().Int(),{type}); Require(id!=0,schema_.LastError());
            functions[id]=[](HostCall& call){call.ReturnInt(call.IsNull(0)?0:static_cast<std::int64_t>(call.ObjectId(0).value));return true;};
            const HostBindingId remove=schema_.AddMethod(api,"Destroy_"+name,schema_.Types().Void(),{type}); Require(remove!=0,schema_.LastError());
            functions[remove]=[this](HostCall& call){if(!call.IsNull(0))objects_.erase(call.ObjectId(0).value);return true;};
            const HostBindingId validate=schema_.AddMethod(api,"Validate_"+name,schema_.Types().Void(),{type}); Require(validate!=0,schema_.LastError());
            functions[validate]=[](HostCall& call){if(call.IsNull(0)){call.Fail("cannot access a null host object");return false;}return true;};
            config_->validators[type]=validate;
        }
        for (const HostGlobal& global:globals)
        {
            const HostBindingId set=schema_.AddMethod(api,"SetGlobal_"+global.name,schema_.Types().Void(),{global.type}); Require(set!=0,schema_.LastError());
            const std::string name=global.name;
            functions[set]=[name](HostCall& call){
                Error error; if(!call.CallerInstance().SetHostObject(name,call.IsNull(0)?ObjectHandle():call.ObjectId(0),error)){call.Fail(error.message);return false;}return true;
            };
        }
        const HostBindingId read=schema_.AddMethod(api,"ReadText",schema_.Types().String(),{schema_.Types().String()}); Require(read!=0,schema_.LastError());
        functions[read]=[this](HostCall& call){
            if(call.IsNull(0)){call.Fail("text file path cannot be null");return false;}
            std::string path=call.String(0); std::replace(path.begin(),path.end(),'\\','/');
            if (!CheckConsoleResourcePath(path, fileError_)) { call.ReturnNull(); return true; }
            const std::string full=resourceRoot_+(resourceRoot_.empty() || resourceRoot_.back()=='/'?"":"/")+path;
            std::string text; if(!TextFile::Read(full,text,fileError_)){call.ReturnNull();return true;}call.ReturnString(text);return true;
        };
        const TypeId stringType = schema_.Types().String();
        const HostBindingId write = schema_.AddMethod(api, "WriteText", schema_.Types().Bool(), {stringType, stringType});
        Require(write != 0, schema_.LastError());
        functions[write] = [this](HostCall& call) {
            if (!outputRoot_) fileError_ = "Headless.WriteText requires --output-root";
            else if (call.IsNull(0) || call.IsNull(1)) fileError_ = "output path and text must be non-null";
            else { call.ReturnBool(outputRoot_->WriteText(call.String(0), call.String(1), fileError_)); return true; }
            call.ReturnBool(false);
            return true;
        };
        const HostBindingId lastError=schema_.AddMethod(api,"LastError",schema_.Types().String(),{}); Require(lastError!=0,schema_.LastError());
        functions[lastError]=[this](HostCall& call){call.ReturnString(fileError_);return true;};
    }
    // 컴파일러와 언어 서버도 보조 API를 추가한 뒤 다시 완성한 멤버 표를 사용한다.
    std::string error;
    Require(schema_.Prepare(error), error);
    bindings_.reset(new HostBindings(schema_,&Resolve,this));
    for (const HostGlobal& global:schema_.Globals()) Require(bindings_->BindGlobal(global.name,NewObject(global.type)),bindings_->LastError());
    for (const HostBinding& member:schema_.Bindings())
    {
        const auto found=functions.find(member.id);
        const std::string path=HostMemberPath(schema_,member);
        HostFunction function=found!=functions.end()?found->second:HostFunction([path](HostCall& call){call.Fail("no host implementation: "+path);return false;});
        Require(bindings_->Bind(member.id,function),bindings_->LastError());
    }
}

// 구현 모듈의 첫 문장보다 먼저 VM이 this를 검사한다. 스키마만 쓸 때는 선언 타입을 유지한다.
bool ConsoleHost::BindTarget(NeoCore::Program& program, NeoCore::Error& error, NeoCore::Instance* instance)
{
    if (!config_) return true;
    const NeoCore::TypeId target = NeoCore::ConsoleCompileAccess::HostTarget(program);
    if (target == NeoCore::InvalidType) return true;
    const auto* self = schema_.FindGlobal("this");
    if (self && self->type == target) return true;
    const NeoCore::ObjectHandle object = NewObject(target);
    return instance ? instance->SetHostObject("this", object, error) : program.SetHostObject("this", object, error);
}
