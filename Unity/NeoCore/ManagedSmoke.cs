using System;
using System.IO;
using System.Net;
using System.Net.Http;
using System.Net.Sockets;
using System.Text;
using System.Threading.Tasks;
using NeoCore.Unity;

internal static class ManagedSmoke
{
    private static Result FinishHttp(Instance instance, Result result)
    {
        for (int i = 0; i < 10000 && result.Status == ExecutionStatus.Suspended; ++i)
        {
            System.Threading.Thread.Sleep(1);
            result = instance.Resume();
        }
        return result;
    }

    private static void Require(bool condition, string message)
    {
        if (!condition) throw new InvalidOperationException(message);
    }

    [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
    private static void DropTemporary(Instance instance)
    {
        instance.Call("MakeList").RequireCompleted();
    }

    private static void ExpectInputError<T>(Action action, string message) where T : Exception
    {
        try { action(); }
        catch (T error)
        {
            Require(error.Message.Contains(message), "expected " + message + ", received " + error.Message);
            return;
        }
        throw new InvalidOperationException("expected rejection with " + message);
    }

    private static void CheckSchemaExport()
    {
        string path = Path.Combine(Path.GetTempPath(), "neo \uD638\uC2A4\uD2B8-" + Guid.NewGuid().ToString("N") + ".json");
        var options = new CompileOptions();
        try
        {
            using (options)
            {
                int calls = 0;
                var actor = options.Object("Actor");
                options.SetResolver((type, id) => { ++calls; return id == 987654321; });
                options.Global("GameObject", actor, 987654321);
                options.Property(actor, "Position", ScriptTypes.Vector3, call =>
                {
                    ++calls;
                    call.Return(Scalar.Vector3(3, 4, 5));
                });
                options.DefineInt("LEVEL", 42);
                ExpectInputError<ArgumentNullException>(() => options.ExportSchema(null), "path");
                ExpectInputError<ArgumentException>(() => options.ExportSchema("\uD800"), "UTF-16");
                ExpectInputError<ArgumentException>(() => options.ExportSchema(path + "\0extra"), "NUL");
                Require(!File.Exists(path), "invalid path must not create a file");
                ExpectInputError<InvalidOperationException>(() => options.ExportSchema(Path.Combine(path, "missing.json")),
                    "cannot write text file");
                options.ExportSchema(path);
                string json = File.ReadAllText(path);
                Require(json.Contains("NeoCore.HostSchema") && json.Contains("GameObject") && json.Contains("Position") &&
                    json.Contains("LEVEL") && !json.Contains("987654321") && calls == 0, "export declarations without callbacks or object IDs");
                ScriptType half = options.Struct("Half");
                ExpectInputError<InvalidOperationException>(() => options.ExportSchema(path), "incomplete host struct 'Half'");
                Require(File.ReadAllText(path) == json && calls == 0, "unfinished struct preserves the existing schema");
                options.DefineFields(half);
                options.DefineInt("BONUS", 1);
                options.ExportSchema(path);
                string updated = File.ReadAllText(path);
                Require(updated.Contains("BONUS") && updated.Contains("Half") && calls == 0, "refresh schema after completing registration");
                using (var program = Program.Compile("export float Get(){return GameObject.Position.x + LEVEL + BONUS;}", "actor.nc", true, options))
                using (var instance = program.CreateInstance())
                    Require(instance.Call("Get").RequireCompleted().AsFloat() == 46 && calls > 0, "live bindings after export");
            }
            ExpectInputError<ObjectDisposedException>(() => options.ExportSchema(path), nameof(CompileOptions));
        }
        finally { File.Delete(path); }
    }

    private static void CheckExitedOwner()
    {
        long before = Resources.AllocationStat(2);
        var main = Program.Compile("export int n=1;");
        var instance = main.CreateInstance();
        Scalar retained = default(Scalar);
        Exception failure = null;
        var owner = new System.Threading.Thread(() =>
        {
            try
            {
                using (var program = Program.Compile("export list<int> items=[1]; export list<int> MakeList(){return [2];}"))
                using (var worker = program.CreateInstance())
                {
                    worker.Run().RequireCompleted();
                    retained = worker.ReadGlobal("items");
                    DropTemporary(worker);
                }
            }
            catch (Exception error) { failure = error; }
        });
        owner.Start();
        owner.Join();
        if (failure != null) throw failure;
        GC.Collect();
        GC.WaitForPendingFinalizers();
        Resources.Drain();
        ExpectInputError<InvalidOperationException>(() => retained.Dispose(), "owning thread");
        ExpectInputError<InvalidOperationException>(() => { var n = retained.Count; }, "owning thread");
        Require(Resources.AllocationStat(2) >= before + 2, "ordinary drain leaves foreign handles alone");
        Resources.DisposeAll();
        Require(!main.IsAlive && !instance.IsAlive, "cleanup reached resources older than the orphan");
        Require(Resources.AllocationStat(2) == before, "cleanup released both retained and finalized lists");
        retained.Dispose();
        Resources.DisposeAll();
    }

    private static void CheckCompiledText(Program program, string expected)
    {
        using (program)
        using (var instance = program.CreateInstance())
            Require(instance.Call("GetText").RequireCompleted().AsString() == expected, "compiler changed valid Unicode");
    }

    private static void CheckCompileText()
    {
        const string valid = "\uD83D\uDE00\uFFFD";
        const string prefix = "\uFEFF// A\r\n// B\r// C\n// \uD55C\uD83D\uDE00";
        const string entry = "import lib;export string GetText(){return lib.Value();}";
        const string location = ":4:11: invalid UTF-16";
        foreach (string invalid in new[] { "\uD83D", "\uDE00", "\uDE00\uD83D" })
        {
            string source = prefix + invalid;
            ExpectInputError<InvalidOperationException>(() => {
                using (Program.Compile(source, "entry.nc")) {}
            }, "entry.nc" + location);
            ExpectInputError<InvalidOperationException>(() => Program.CompileImage(source, "image.nc"), "image.nc" + location);
            using (var stream = new MemoryStream())
            {
                ExpectInputError<InvalidOperationException>(() =>
                    Program.CompileImageToStream(source, stream, "stream.nc"), "stream.nc" + location);
                Require(stream.Length == 0, "invalid source wrote a partial image");
            }
            using (var options = new CompileOptions())
            {
                options.SetModuleLoader((name, importer) => new ModuleSource(source, "lib.nc"));
                ExpectInputError<InvalidOperationException>(() => {
                    using (Program.Compile(entry, "entry.nc", true, options)) {}
                }, "lib.nc" + location);
                ExpectInputError<InvalidOperationException>(() =>
                    Program.CompileImage(entry, "entry.nc", false, options), "lib.nc" + location);
                ExpectInputError<ArgumentException>(() => options.DefineString("CAPTION", "a\n\"\uD83D\uDE00" + invalid), "UTF-16 index 5");
                options.DefineString("CAPTION", valid);
                CheckCompiledText(Program.Compile("export string GetText(){return CAPTION;}", "define.nc", true, options), valid);
            }
        }

        ExpectInputError<InvalidOperationException>(() =>
            Program.CompileImage("\uFEFFprint(\"\uD83D\");", "literal.nc"), "literal.nc:1:8: invalid UTF-16");
        ExpectInputError<InvalidOperationException>(() =>
            Program.CompileImage("//\0\uD83D", "nul.nc"), "nul.nc:1:3: NUL character");
        ExpectInputError<ArgumentException>(() => Program.CompileImage("", "a\uDE00.nc"), "UTF-16 index 1");
        using (var options = new CompileOptions())
        {
            ExpectInputError<ArgumentException>(() => options.DefineInt("A\uD83D", 1), "UTF-16 index 1");
            ExpectInputError<ArgumentException>(() => options.DefineIdentifier("ID", "ab\uDE00"), "UTF-16 index 2");
            ScriptType owner = options.Object("Service");
            options.Method(owner, "Save", ScriptTypes.Void, new[] { ScriptTypes.Int, ScriptTypes.String }, call => {});
            ExpectInputError<ArgumentException>(() =>
                options.MethodDefaults(owner, "Save", "1", "\"\uD83D\""), "UTF-16 index 1");
            options.MethodDefaults(owner, "Save", "1", "\"" + valid + "\"");
        }
        using (var options = new CompileOptions())
        {
            options.SetModuleLoader((name, importer) =>
                new ModuleSource("public string Value(){return \"" + valid + "\";}", "lib.nc"));
            CheckCompiledText(Program.LoadImage(Program.CompileImage(entry, "entry.nc", true, options)), valid);
        }
        string script = "\uFEFFexport string GetText(){return \"" + valid + "\";}";
        CheckCompiledText(Program.Compile(script), valid);
        using (var stream = new MemoryStream())
        {
            Program.CompileImageToStream(script, stream);
            CheckCompiledText(Program.LoadImage(stream.ToArray()), valid);
        }
    }

    private static void CheckHttpHeaders()
    {
        using (var message = new HttpRequestMessage { Content = new ByteArrayContent(new byte[0]) })
        {
            foreach (var name in new[] { "", "A B", "A:B", "A\tB", "A\0B", "A\rB", "A\nB", "A\uD55C" })
                ExpectInputError<ArgumentException>(() => HttpClientTransport.AddHeader(message, name, "x"), "Invalid HTTP header");
            foreach (var value in new[] { "a\rb", "a\nb", "a\0b", "a\u001fb", "a\u007fb" })
                foreach (var name in new[] { "X-Test", "Content-Type" })
                    ExpectInputError<ArgumentException>(() => HttpClientTransport.AddHeader(message, name, value),
                        "Invalid HTTP header value");
            Require(!message.Headers.Contains("X-Test") && !message.Content.Headers.Contains("Content-Type"),
                "rejected HTTP header changed the message");
            HttpClientTransport.AddHeader(message, "X-Empty", "");
            HttpClientTransport.AddHeader(message, "X-Test", "one\t\uD55C two");
            HttpClientTransport.AddHeader(message, "Content-Type", "text/plain");
            Require(message.Headers.Contains("X-Empty") && message.Headers.Contains("X-Test") &&
                message.Content.Headers.Contains("Content-Type"), "valid request and content headers");
        }

        var server = new TcpListener(IPAddress.Loopback, 0);
        server.Start();
        try
        {
            using (var transport = new HttpClientTransport())
            using (var options = new CompileOptions())
            {
                options.SetHttpTransport(transport.Send);
                using (var program = Program.Compile(
                    "import system; bool received=false; void Done(bool ok,string body){received=ok && body==\"ok\";}" +
                    "export bool Check(string url,string value){AsyncRequest r=system.async_create();" +
                    "r.add_header(\"X-Test\",value); r.get(5000,url,Done); return r.wait() && received;}",
                    "headers.nc", true, options))
                using (var instance = program.CreateInstance())
                {
                    var url = Scalar.String("http://" + server.LocalEndpoint + "/");
                    var failed = instance.Call("Check", url, Scalar.String("a\nb"));
                    Require(failed.Status == ExecutionStatus.Failed &&
                        failed.Error.Contains("AsyncRequest.add_header: invalid HTTP header value") && !server.Pending(),
                        "invalid HTTP header should fail before sending");
                    var reply = Task.Run(() => {
                        using (var peer = server.AcceptTcpClient())
                        using (var stream = peer.GetStream())
                        using (var reader = new StreamReader(stream, Encoding.ASCII))
                        {
                            peer.ReceiveTimeout = 5000;
                            string line;
                            bool found = false;
                            while (!string.IsNullOrEmpty(line = reader.ReadLine()))
                                if (line.Equals("X-Test: header", StringComparison.OrdinalIgnoreCase)) found = true;
                            byte[] bytes = Encoding.ASCII.GetBytes("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok");
                            stream.Write(bytes, 0, bytes.Length);
                            return found;
                        }
                    });
                    Require(FinishHttp(instance, instance.Call("Check", url, Scalar.String("header"))).RequireCompleted().AsBool() &&
                        reply.Wait(5000) && reply.Result, "managed HTTP header round trip");
                }
            }
        }
        finally { server.Stop(); }
    }

    private sealed class BadMessageException : Exception
    {
        private readonly bool throwOnRead;
        public BadMessageException(bool throwOnRead) { this.throwOnRead = throwOnRead; }
        public override string Message
        {
            get
            {
                if (throwOnRead) throw new InvalidOperationException("unreadable message");
                return null;
            }
        }
    }

    [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
    private static WeakReference[] ExerciseCallbackFailures(Func<Exception> failure, string original)
    {
        Func<string, string, ModuleSource> loader = (name, importer) => throw failure();
        using (var options = new CompileOptions())
        {
            options.SetModuleLoader(loader);
            for (int i = 0; i < 3; ++i)
                ExpectInputError<InvalidOperationException>(() => {
                    using (Program.Compile("import child;", "entry.nc", true, options)) { }
                }, "entry.nc:1:1: " + (original ?? "Module loader failed"));
        }

        Action<HostCall> host = call => throw failure();
        int requests = 0;
        Func<HttpRequest, HttpResponse> transport = request => {
            if (++requests == 1) throw failure();
            return new HttpResponse(true, "recovered");
        };
        using (var options = new CompileOptions())
        {
            var service = options.Object("Service");
            options.SetResolver((type, id) => id == 7);
            options.Global("Host", service, 7);
            options.Method(service, "Raise", ScriptTypes.Void, new ScriptType[0], host);
            options.Property(service, "Value", ScriptTypes.Int, host, host);
            options.Event(service, "Changed", options.Function(ScriptTypes.Void), host);
            options.SetHttpTransport(transport);
            const string source =
                "import system;\n" +
                "export void Method(){Host.Raise();}\n" +
                "export int Getter(){return Host.Value;}\n" +
                "export void Setter(){Host.Value=1;}\n" +
                "void OnChanged(){} export void Event(){Host.AddEvent(\"Changed\",OnChanged);}\n" +
                "string reply=\"\";\n" +
                "void Done(bool ok,string text){reply=(ok ? \"ok:\" : \"failed:\")..text;}\n" +
                "export string Request(){AsyncRequest r=system.async_create();reply=\"\";" +
                "r.get(5000,\"https://sample.invalid/test\",Done);return r.wait() ? reply : \"timeout\";}";
            using (var program = Program.Compile(source, "callbacks.nc", true, options))
            using (var instance = program.CreateInstance())
            {
                foreach (string name in new[] { "Method", "Getter", "Setter", "Event" })
                {
                    Result result = instance.Call(name);
                    Require(result.Status == ExecutionStatus.Failed && result.SourceName == "callbacks.nc" &&
                        result.Error.Contains(original ?? "Host callback failed"), name + " failure: " + result.Error);
                }
                string failed = FinishHttp(instance, instance.Call("Request")).RequireCompleted().AsString();
                Require(failed == "failed:" + (original ?? "HTTP transport failed"), "HTTP failure: " + failed);
                Require(FinishHttp(instance, instance.Call("Request")).RequireCompleted().AsString() == "ok:recovered",
                    "HTTP worker handles the next request");
            }
        }
        return new[] { new WeakReference(loader), new WeakReference(host), new WeakReference(transport) };
    }

    private static void CheckCallbackFailures()
    {
        var normal = ExerciseCallbackFailures(() => new InvalidOperationException("original message"), "original message");
        var missing = ExerciseCallbackFailures(() => new BadMessageException(false), null);
        var unreadable = ExerciseCallbackFailures(() => new BadMessageException(true), null);
        GC.Collect();
        GC.WaitForPendingFinalizers();
        GC.Collect();
        foreach (var callbacks in new[] { normal, missing, unreadable })
        {
            Require(!callbacks[0].IsAlive, "failed module loader released");
            Require(!callbacks[1].IsAlive, "failed host callbacks released");
            Require(!callbacks[2].IsAlive, "failed HTTP transport released");
        }
    }

    private static void CheckHttpStatus()
    {
        using (var options = new CompileOptions())
        {
            options.SetHttpTransport(request => request.Method == "GET"
                ? new HttpResponse(true, "same", statusCode: 404)
                : new HttpResponse(true, "same"));
            using (var program = Program.Compile(
                "import system; AsyncRequest r=system.async_create(); int seen=0;"+
                "void Done(bool ok,string body){if(ok && body==\"same\") seen=r.status_code();}"+
                "export bool Check(){"+
                "r.get(5000,\"https://sample.invalid/missing\",Done);"+
                "if(!r.wait() || seen!=404 || r.status_code()!=404) return false;"+
                "r=system.async_create(); r.post(5000,\"https://sample.invalid/save\",\"\",Done);"+
                "return r.wait() && seen==0 && r.status_code()==0;}", "http.nc", true, options))
            using (var instance = program.CreateInstance())
                Require(FinishHttp(instance, instance.Call("Check")).RequireCompleted().AsBool(), "managed HTTP status and unspecified code");
        }
    }

    private static void CheckPreparedGlobals()
    {
        const string script = "export int x=7; int Load(){sleep(0);return x+1;} export int y=Load();" +
            "export list<int> values=[3,5];";
        foreach (bool image in new[] { false, true })
        using (var program = image ? Program.LoadImage(Program.CompileImage(script)) : Program.Compile(script))
        using (var instance = program.CreateInstance())
        {
            using (var before = instance.ReadGlobal("values"))
                Require(before.Kind == ScalarKind.Null, "list was created before Run");
            instance.WriteGlobal("x", Scalar.Int(42));
            Require(instance.ReadGlobal("x").AsInt() == 42 && instance.ReadGlobal("y").AsInt() == 0 &&
                !instance.IsSuspended, "global access ran user code");
            Require(instance.Run().Status == ExecutionStatus.Suspended, "expected Load to suspend");
            instance.Resume().RequireCompleted();
            Require(instance.ReadGlobal("y").AsInt() == 43, "deferred initializer did not observe host input");
            using (var values = instance.ReadGlobal("values"))
            using (var alias = instance.ReadGlobal("values"))
                Require(values.SameStorage(alias) && values.At(0).AsInt() == 3, "list initializer did not run on resume");
            instance.Reset();
            Require(instance.ReadGlobal("x").AsInt() == 7 && instance.ReadGlobal("y").AsInt() == 0,
                "reset did not restore prepared globals");
            using (var after = instance.ReadGlobal("values"))
                Require(after.Kind == ScalarKind.Null, "reset executed the list initializer");
        }
    }

    private static void CheckLimitedRun()
    {
        const string script = "export int n=3;for(int i in 0,2000){n++;}export int Read(){return n;}";
        using (var program = Program.Compile(script))
        using (var instance = program.CreateInstance())
        {
            Require(instance.ReadGlobal("n").AsInt() == 3, "prepared value before limited Run");
            Require(instance.RunLimited(-1, 16).Status == ExecutionStatus.Suspended, "limited top-level execution");
            Require(instance.Call("Read").Status == ExecutionStatus.Failed, "call during suspended Run");
            Require(instance.Resume(0, 16).Status == ExecutionStatus.Suspended, "limited top-level resume");
            instance.Resume().RequireCompleted();
            Require(instance.Call("Read").RequireCompleted().AsInt() == 2003, "complete top-level loop once");
            instance.Reset();
            Require(instance.RunLimited(0, 0).Status == ExecutionStatus.Suspended, "top-level time slice");
            instance.Reset();
            Require(!instance.IsSuspended && instance.ReadGlobal("n").AsInt() == 3, "reset a suspended Run");
        }
    }

    private static void CheckCollectionTypes()
    {
        using (var options = new CompileOptions())
        {
            string error = null;
            try { options.Map(ScriptTypes.Quaternion, ScriptTypes.Int); }
            catch (InvalidOperationException exception) { error = exception.Message; }
            Require(error == "map keys must be int, enum or string", "reject Quaternion map key");
            error = null;
            try { options.Set(ScriptTypes.Float); }
            catch (InvalidOperationException exception) { error = exception.Message; }
            Require(error == "set elements must be int, enum or string", "reject float set element");
            var row = options.Struct("Row");
            options.DefineFields(row, new ScriptField("value", ScriptTypes.Int));
            foreach (var element in new[] { ScriptTypes.String, options.Object("Actor"), row,
                options.List(ScriptTypes.Int), options.Array(ScriptTypes.Int), options.Function(ScriptTypes.Int) })
                ExpectInputError<InvalidOperationException>(() => options.Array(element),
                    "array elements must be non-null int, float, bool, enum, or vector types");
            ExpectInputError<InvalidOperationException>(() => options.Array32(ScriptTypes.Bool),
                "array32 elements must be non-null int or float types");
            options.Array(ScriptTypes.Quaternion);
            options.Array32(ScriptTypes.Float);
            options.Map(ScriptTypes.String, ScriptTypes.Quaternion);
            options.Set(ScriptTypes.Int);
        }
    }

    private static void CheckMigratedBoundaries()
    {
        Scalar retained=default(Scalar);
        using(var options=new CompileOptions())
        {
            ScriptType service=options.Object("Service");
            ScriptType point=options.Struct("Point");
            options.DefineFields(point,new ScriptField("name",ScriptTypes.String),new ScriptField("position",ScriptTypes.Vector3));
            ScriptType callbackType=options.Function(ScriptTypes.Int,ScriptTypes.Int);
            options.Array32(ScriptTypes.Float);
            options.DefineInt("BUILD_VALUE",7);
            options.DefineFloat("BUILD_FLOAT",-0.0);
            options.DefineString("BUILD_NAME","a\"b\nc");
            bool rejectedNul=false; try { options.DefineString("BAD_NUL","a\0b"); } catch(ArgumentException) { rejectedNul=true; }
            Require(rejectedNul,"unsupported define NUL is rejected rather than changed");
            bool alive=true;
            options.SetResolver((type,id)=>alive && id==17);
            options.Global("Host",service,17);
            options.Method(service,"Twice",ScriptTypes.Int,new[]{ScriptTypes.Int},call=>call.ReturnInt(call.Int(0)*2));
            options.MethodDefaults(service,"Twice","21");
            bool badDefault=false;
            try { options.MethodDefaults(service,"Twice","null"); } catch(InvalidOperationException) { badDefault=true; }
            Require(badDefault,"nonnullable host default is rejected without replacing the previous default");
            options.Method(service,"Echo",point,new[]{point},call=>{ using(var value=call.Argument(0)) call.Return(value); });
            options.Method(service,"Save",ScriptTypes.Void,new[]{callbackType},call=>{ retained.Dispose(); retained=call.Argument(0); });
            options.Method(service,"Reenter",ScriptTypes.Int,new[]{callbackType},call=>{ using(var value=call.Argument(0)) call.ReturnInt(call.Call(value,Scalar.Int(6)).RequireCompleted().AsInt()); });
            options.SetModuleLoader((name,importer)=>new ModuleSource("public int Add(int a,int b){return a+b;}","maths.nc"));
            string source="import maths as m;\n"
                +"export Vector3 position=Vector3(1,2,3); position.x=4.0;\n"
                +"export int Twice(int n){return Host.Twice(m.Add(n,1));}\n"
                +"if(Host.Twice()!=42){int zero=0;print(1/zero);}\n"
                +"export int BuildValue(){return BUILD_VALUE;}\n"
                +"export float BuildFloat(){return BUILD_FLOAT;}\n"
                +"export string BuildName(){return BUILD_NAME;}\n"
                +"export Point Echo(Point p){return Host.Echo(p);}\n"
                +"export Vector3 V(Vector3 v){return v;}\n"
                +"export Quaternion Q(Quaternion v){return v;}\n"
                +"export list<int> MakeList(){return [3,5];}\n"
                +"export array<float> MakeArray(){return array<float>(3,7.5);}\n"
                +"export int Read(list<int> a){return a[0];}\n"
                +"export void Save(){int base=10; Host.Save(fn(int n)->int {return base+n;});}\n"
                +"export int Reenter(){return Host.Reenter(fn(int n)->int {return n+2;});}\n"
                +"export int Loop(int n){int s=0; for(int i in 0,n){s+=i;} return s;}\n";
            byte[] image=NeoCore.Unity.Program.CompileImage(source,"migrated.nc",true,options);
            using(var program=NeoCore.Unity.Program.Compile(source,"migrated.nc",true,options))
            using(var instance=program.CreateInstance())
            {
                options.Dispose();
                GC.Collect(); GC.WaitForPendingFinalizers();
                Require(instance.Call("Twice",Scalar.Int(4)).RequireCompleted().AsInt()==10,"schema callback roots after options disposal");
                Require(instance.Call("BuildValue").RequireCompleted().AsInt()==7,"typed integer define");
                Require(BitConverter.DoubleToInt64Bits(instance.Call("BuildFloat").RequireCompleted().AsFloat())<0,"define preserves signed zero");
                Require(instance.Call("BuildName").RequireCompleted().AsString()=="a\"b\nc","typed string define escapes");
                Require(instance.Call("Reenter").RequireCompleted().AsInt()==8,"typed script reentry");
                using(var function=program.FindFunction("Twice"))
                    Require(instance.Call(function,Scalar.Int(2)).RequireCompleted().AsInt()==6,"cached named function handle");
                using(var value=program.CreateValue("Point",Scalar.String("a\0b"),Scalar.Vector3(1,2,3)))
                using(var result=instance.Call("Echo",value).RequireCompleted())
                {
                    result.Set(0,Scalar.String("changed"));
                    Require(value.At(0).AsString()=="a\0b","struct callback copies values");
                    bool rejectedJsonNul=false; try { program.ToJson(value); } catch(InvalidOperationException) { rejectedJsonNul=true; }
                    Require(rejectedJsonNul,"JSON rejects NUL while host strings retain it");
                    value.Set(0,Scalar.String("a\"b"));
                    string json=program.ToJson(value,true);
                    using(var decoded=program.ParseJson("Point",json))
                        Require(decoded.At(0).AsString()=="a\"b" && decoded.At(1).AsVector3().z==3,"typed JSON struct/vector roundtrip");
                }
                Require(instance.Call("V",Scalar.Vector3(1,2,3)).RequireCompleted().AsVector3().y==2,"Vector3 managed conversion");
                var q=instance.Call("Q",Scalar.Quaternion(1,2,3,4)).RequireCompleted().AsQuaternion();
                Require(q.w==1 && q.x==2 && q.z==4,"Quaternion wxyz boundary");
                Require(instance.Call("V",Scalar.Vector4(1,2,3,4)).Status==ExecutionStatus.Failed,"exact vector signature rejects prefix conversion");
                using(var array=instance.Call("MakeArray").RequireCompleted())
                {
                    array.CopyFrom(new[]{1.0,2.0,3.0});
                    var numbers=new double[2]; array.CopyTo(numbers,1);
                    Require(numbers[0]==2 && numbers[1]==3,"dense array bulk copy");
                    array.Resize(4);
                    Require(array.At(2).AsFloat()==3 && array.At(3).AsFloat()==7.5,"array growth retains original fill");
                    bool wrong=false; try { array.CopyFrom(new float[]{1,2,3}); } catch(InvalidOperationException) { wrong=true; }
                    Require(wrong,"bulk copy rejects storage width mismatch");
                }
                using(var compact=program.CreateValue("array32<float>"))
                {
                    compact.Resize(2); compact.CopyFrom(new float[]{1.5f,2.5f});
                    var numbers=new float[2]; compact.CopyTo(numbers);
                    Require(numbers[0]==1.5f && numbers[1]==2.5f,"compact float32 bulk copy");
                    bool overflow=false; try { using(program.ParseJson("array32<float>","[1e100]")){} } catch(InvalidOperationException){overflow=true;}
                    Require(overflow,"JSON float32 overflow rejected");
                }
                Require(instance.ReadGlobal("position").AsVector3().x==4,"boxed vector global read");
                instance.WriteGlobal("position",Scalar.Vector3(9,8,7));
                Require(instance.ReadGlobal("position").AsVector3().x==9,"boxed vector global write");
                using(var list=instance.Call("MakeList").RequireCompleted())
                using(var copy=list.Clone())
                {
                    using(var alias=list.Retain())
                    {
                        Require(list.SameStorage(alias) && !list.SameStorage(copy),"retained handle and independent clone");
                        alias.Set(0,Scalar.Int(99));
                    }
                    Require(list.At(0).AsInt()==99,"retained handle has independent lifetime");
                    list.Reserve(32); list.Append(Scalar.Int(7)); list.RemoveAt(1);
                    Require(instance.Call("Read",list).RequireCompleted().AsInt()==99 && list.Count==2,"typed collection host mutations");
                    Require(copy.At(0).AsInt()==3 && copy.Count==2,"clone preserves original values");
                    bool rejected=false; try { list.Resize(ulong.MaxValue); } catch(InvalidOperationException) { rejected=true; }
                    Require(rejected && list.Count==2,"wide count rejected before allocation");
                }
                instance.Call("Save").RequireCompleted();
                Require(instance.Call(retained,Scalar.Int(3)).RequireCompleted().AsInt()==13,"retained script closure");
                Require(instance.CallLimited("Loop",-1,16,Scalar.Int(100)).Status==ExecutionStatus.Suspended,"instruction budget suspension");
                Result budget;
                do { budget=instance.Resume(0,16); } while(budget.Status==ExecutionStatus.Suspended);
                Require(budget.RequireCompleted().AsInt()==4950,"budget resumption");
                Require(image.Length>0,"typed image export");
                long before=NeoCore.Unity.Resources.AllocationStat(2);
                for(int i=0;i<80;++i) DropTemporary(instance);
                GC.Collect(); GC.WaitForPendingFinalizers(); NeoCore.Unity.Resources.Drain();
                program.SetDeferredDestruction(true);
                program.CollectGarbage();
                program.CollectGarbage(true);
                Require(!program.HasPendingCollection,"forced collection");
                program.SetDeferredDestruction(false);
                program.CollectGarbageForFrame(100);
                long after=NeoCore.Unity.Resources.AllocationStat(2);
                Require(after<=before+1,"discarded managed values release on owning thread: "+before+" -> "+after);
                alive=false;
                Require(instance.Call("Twice",Scalar.Int(1)).Status==ExecutionStatus.Failed,"destroyed native ID rejected");
                alive=true; instance.Reset();
                Require(instance.Call(retained,Scalar.Int(1)).Status==ExecutionStatus.Failed,"reset invalidates captured closure");
                retained.Dispose();
            }
        }
        using(var stream=new System.IO.MemoryStream())
        {
            NeoCore.Unity.Program.CompileImageToStream("export int Value(){return 43;}",stream,"stream.nc");
            stream.Position=0;
            using(var loaded=NeoCore.Unity.Program.LoadImageFromStream(stream,stream.Length))
            using(var instance=loaded.CreateInstance())
                Require(instance.Call("Value").RequireCompleted().AsInt()==43,"typed stream image roundtrip");
            bool over=false;
            try { NeoCore.Unity.Program.LoadImageFromStream(stream,(long)uint.MaxValue+1); }
            catch(ArgumentOutOfRangeException) { over=true; }
            Require(over,"oversized stream rejected before allocation");
        }
        using(var loaded=NeoCore.Unity.Program.LoadImage(NeoCore.Unity.Program.CompileImage("export int Value(){return 42;}","image.nc")))
        using(var instance=loaded.CreateInstance()) Require(instance.Call("Value").RequireCompleted().AsInt()==42,"typed image roundtrip");
        var printed = new System.Collections.Generic.List<string>();
        Diagnostics.SetLogSink(printed.Add, null);
        try
        {
            using (var program = Program.Compile("print(42); export void Show(string text){ print(\"\"); print(text, \"!\"); }", "log.nc"))
            using (var instance = program.CreateInstance())
            {
                instance.Run().RequireCompleted();
                instance.Call("Show", Scalar.String("ab\0cd")).RequireCompleted();
            }
            Require(printed.Count == 3 && printed[0] == "42" && printed[1] == "" && printed[2] == "ab\uFFFDcd!",
                "managed log messages include empty output and text after NUL");
        }
        finally { Diagnostics.ClearLogSink(); }
    }

    private static void CheckHostEvents()
    {
        var callbacks = new System.Collections.Generic.Dictionary<ulong, Scalar[]>();
        using (var options = new CompileOptions())
        {
            ScriptType entity = options.Object("Entity");
            options.SetResolver((type, id) => id == 7);
            options.Global("GameObject", entity, 7);
            Action<HostCall> save = call =>
            {
                Require(call.ReceiverId == 7 && call.CallerInstanceId != 0, "event receiver and caller identity");
                Scalar[] entries;
                if (!callbacks.TryGetValue(call.CallerInstanceId, out entries))
                {
                    entries = new Scalar[2];
                    callbacks.Add(call.CallerInstanceId, entries);
                }
                int index = call.String(0) == "OnUpdate" ? 0 : 1;
                entries[index].Dispose();
                entries[index] = call.Argument(1);
            };
            options.Event(entity, "OnUpdate", options.Function(ScriptTypes.Void, ScriptTypes.Float), save);
            options.Event(entity, "OnQuery", options.Function(ScriptTypes.Int, ScriptTypes.String), save);
            string source = "int count=0; void OnUpdate(float dt){count+=int(dt);}\n"
                + "int OnQuery(string name){return count+name.len();}\n"
                + "GameObject.AddEvent(\"OnUpdate\",OnUpdate); GameObject.AddEvent(\"OnQuery\",OnQuery);\n"
                + "export int Count(){return count;}\n";
            bool rejected = false;
            try { using (NeoCore.Unity.Program.Compile("void Bad(int dt){} GameObject.AddEvent(\"OnUpdate\",Bad);", "bad-event.nc", true, options)) {} }
            catch (InvalidOperationException) { rejected = true; }
            Require(rejected, "managed event callback signature checked before execution");
            try
            {
                using (var program = NeoCore.Unity.Program.Compile(source, "events.nc", true, options))
                using (var first = program.CreateInstance())
                using (var second = program.CreateInstance())
                {
                    first.Run().RequireCompleted(); second.Run().RequireCompleted();
                    Require(first.Id != second.Id && callbacks.Count == 2, "retained events keyed by caller instance");
                    first.Call(callbacks[first.Id][0], Scalar.Float(5)).RequireCompleted();
                    Require(first.Call(callbacks[first.Id][1], Scalar.String("abc")).RequireCompleted().AsInt() == 8,
                        "private function event with distinct signature and result");
                    Require(second.Call("Count").RequireCompleted().AsInt() == 0, "event does not execute on peer instance");
                    Require(first.Call("OnUpdate", Scalar.Float(1)).Status == ExecutionStatus.Failed, "registered callback does not require export");
                    ulong oldId = first.Id;
                    foreach (Scalar value in callbacks[oldId]) value.Dispose();
                    callbacks.Remove(oldId);
                    first.Reset();
                    Require(first.Id == oldId, "reset retains ID after host cancels registrations");
                }
            }
            finally { foreach (Scalar[] entries in callbacks.Values) foreach (Scalar value in entries) value.Dispose(); }
        }
    }

    private static void CheckNullCollections()
    {
        using (var program = NeoCore.Unity.Program.Compile(
            "import system;export set<string> Make(){return set<string>();}"
            + "export set<int> Ints(){return set<int>();}"
            + "export int Count(array<int> values){return values.len();}", "null-collections.nc", true))
        using (var instance = program.CreateInstance())
        using (var values = instance.Call("Make").RequireCompleted())
        {
            bool nullRejected = false;
            try { values.Append(Scalar.Null()); } catch (InvalidOperationException) { nullRejected = true; }
            Require(nullRejected && values.Count == 0, "managed string set rejects null");
            Require(!values.Contains(Scalar.Null()) && !values.Remove(Scalar.Null()), "managed null set queries return false");
            Require(program.ToJson(values) == "[]", "managed rejected set insertion leaves empty JSON");
            bool jsonRejected = false;
            try { using (var decoded = program.ParseJson("set<string>", "[null]")) {} }
            catch (InvalidOperationException failure) { jsonRejected = failure.Message.Contains("$[0]"); }
            Require(jsonRejected, "managed string set rejects null JSON at its path");
            using (var integers = instance.Call("Ints").RequireCompleted())
            {
                bool rejected = false;
                try { integers.Append(Scalar.Null()); } catch (InvalidOperationException) { rejected = true; }
                Require(rejected && integers.Count == 0, "managed int set rejects null");
            }
            Result failed = instance.Call("Count", Scalar.Null());
            Require(failed.Status == ExecutionStatus.Failed && failed.Error.Contains("null array"),
                "managed null array parameter fails safely");
        }
    }

    private static void CheckScriptJson()
    {
        using (var options = new CompileOptions())
        {
            ScriptType resource = options.Object("JsonResource");
            ScriptType payload = options.Struct("JsonPayload");
            options.DefineFields(payload, new ScriptField("id", ScriptTypes.Int),
                new ScriptField("name", ScriptTypes.String), new ScriptField("values", options.List(ScriptTypes.Float)),
                new ScriptField("note", options.Nullable(ScriptTypes.String)));
            options.SetResolver((type, id) => id == 9);
            options.Global("Resource", resource, 9);
            bool returnAccepted = false;
            options.Method(resource, "LoadJson", payload, new[] { ScriptTypes.String }, call =>
            {
                string path = call.String(0);
                string json = path == "valid" ? "{\"id\":9007199254740993,\"name\":\"loaded\",\"values\":[1,2.5],\"note\":\"old\",\"note\":null}"
                    : path == "missing" ? "{\"id\":1}" : "{\"id\":1.5,\"name\":\"fraction\",\"values\":[],\"note\":null}";
                returnAccepted = path == "relaxed" ? call.ReturnJson(json, false) : call.ReturnJson(json);
            });
            options.Method(resource, "LoadWide", ScriptTypes.Float, new[] { ScriptTypes.Bool }, call =>
                returnAccepted = call.ReturnJson("9223372036854775808", call.Bool(0)));
            options.Method(resource, "LoadWideInt", ScriptTypes.Int, new[] { ScriptTypes.Bool }, call =>
                returnAccepted = call.ReturnJson("9223372036854775808", call.Bool(0)));
            string source = "import system;\n"
                + "export int loads=0;\n"
                + "export JsonPayload Load(string path){JsonPayload p=Resource.LoadJson(path);loads+=1;return p;}\n"
                + "export JsonPayload Decode(string text){return system.jsonDecode<JsonPayload>(text);}\n"
                + "export string Encode(JsonPayload value){return system.jsonEncode(value,true);}\n"
                + "export float Wide(bool strict){return Resource.LoadWide(strict);}\n"
                + "export int WideInt(bool strict){return Resource.LoadWideInt(strict);}\n";
            using (var program = NeoCore.Unity.Program.Compile(source, "script-json.nc", true, options))
            using (var instance = program.CreateInstance())
            {
                using (var value = instance.Call("Load", Scalar.String("valid")).RequireCompleted())
                {
                    Require(returnAccepted && value.At(0).AsInt() == 9007199254740993L, "ReturnJson uses declared result and preserves int64");
                    Require(value.At(3).Kind == ScalarKind.Null, "ReturnJson preserves last duplicate null member");
                    using (var values = value.At(2))
                        Require(values.At(1).AsFloat() == 2.5, "ReturnJson builds nested typed collections");
                    string json = instance.Call("Encode", value).RequireCompleted().AsString();
                    Require(json.Contains("\"note\":null"), "script encoding retains nullable field");
                    using (var decoded = instance.Call("Decode", Scalar.String(json)).RequireCompleted())
                        Require(decoded.At(0).AsInt() == 9007199254740993L && decoded.At(1).AsString() == "loaded"
                            && decoded.At(3).Kind == ScalarKind.Null,
                            "script JSON roundtrip through managed calls");
                }
                foreach (string bad in new[] { "missing", "fraction", "relaxed" })
                {
                    Result error = instance.Call("Load", Scalar.String(bad));
                    Require(!returnAccepted && error.Status == ExecutionStatus.Failed && error.Line == 3
                        && error.SourceName == "script-json.nc", "ReturnJson failure persists after managed callback returns");
                    Require(instance.ReadGlobal("loads").AsInt() == 1, "invalid JSON skips caller continuation");
                }
                foreach (bool strict in new[] { true, false })
                {
                    Result rejected = instance.Call("WideInt", Scalar.Bool(strict));
                    Require(!returnAccepted && rejected.Status == ExecutionStatus.Failed
                        && (!strict || rejected.Error.Contains("integer outside int64 range")),
                        "ReturnJson rejects a wide integer for an int result");
                    using (var wide = instance.Call("Wide", Scalar.Bool(strict)).RequireCompleted())
                        Require(returnAccepted && wide.AsFloat() == 9223372036854775808.0,
                            "ReturnJson widens a finite integer for a float result after integer failure");
                }
                Require(instance.Call("Decode", Scalar.String("{}")).Status == ExecutionStatus.Failed,
                    "script JSON rejects invalid shape through managed boundary");
            }
        }
    }

    private static void CheckJobLoaderReentry()
    {
        using (var options = new CompileOptions())
        {
            Instance caller = null;
            bool fail = true;
            options.SetModuleLoader((name, importer) => {
                caller.Call("Notify", Scalar.Int(fail ? 0 : 1));
                return new ModuleSource("export void Work(){}", "worker.nc");
            });
            const string source = "import jobs; export int Notify(int n){return 1/n;}" +
                "export string Open(){JobPool p=jobs.open(\"worker\",1); p.close(); return \"ok\";}";
            using (var program = Program.Compile(source, "jobs.nc", true, options))
            using (var instance = program.CreateInstance())
            {
                caller = instance;
                var result = instance.Call("Open");
                Require(result.Status == ExecutionStatus.Failed && result.Error.Contains("integer division by zero"),
                    "job loader must preserve the nested error");
                fail = false;
                Require(instance.Call("Open").RequireCompleted().AsString() == "ok", "open after a failed job loader");
            }
        }
    }

    private static int Main(string[] args)
    {
        try
        {
            CheckExitedOwner();
            string source = File.ReadAllText(args[0]);
            using (var program = NeoCore.Unity.Program.Compile(source, "demo.nc"))
            using (var first = program.CreateInstance())
            using (var second = program.CreateInstance())
            {
                first.Run().RequireCompleted();
                program.Dispose();
                for (int i = 0; i != 16; ++i)
                {
                    double time = i * 0.125;
                    Require(first.Call("Update", Scalar.Float(0.125), Scalar.Float(time)).RequireCompleted().AsBool() == (i == 0), "first tick flag");
                    Require(Math.Abs(first.Call("PositionX").RequireCompleted().AsFloat() - (float)(Math.Sin(time) * 2)) < 0.000001, "managed wobble x");
                    Require(first.Call("PositionY").RequireCompleted().AsFloat() == 1.125, "managed wobble y");
                    Require(Math.Abs(first.Call("PositionZ").RequireCompleted().AsFloat() - (float)(Math.Cos(time) * 2)) < 0.000001, "managed wobble z");
                }
                Require(first.Call("Ticks").RequireCompleted().AsInt() == 16, "first instance ticks");
                Require(second.Call("Ticks").RequireCompleted().AsInt() == 0, "independent instance ticks");
                Require(first.Call("Update", Scalar.Bool(true), Scalar.Float(0)).Status == ExecutionStatus.Failed, "checked argument type");
                Require(first.Call("Ticks").RequireCompleted().AsInt() == 16, "rejected call has no side effects");
            }
            source = "export int I(int x) { return x; }\n"
                + "export float F(float x) { return x; }\n"
                + "export string S(string x) { return x; }\n"
                + "export bool B(bool x) { return x; }\n"
                + "export string N() { return null; }\n"
                + "export int Wait() { sleep(0); return 42; }\n"
                + "export int Bad() { int zero = 0; return 1 / zero; }\n";
            using (var program = NeoCore.Unity.Program.Compile(source, "boundary.nc"))
            using (var instance = program.CreateInstance())
            {
                Require(instance.Call("I", Scalar.Int(9007199254740993L)).RequireCompleted().AsInt() == 9007199254740993L, "exact int64");
                Require(instance.Call("F", Scalar.Float(1.0000000000000002)).RequireCompleted().AsFloat() == 1.0000000000000002, "binary64 precision");
                Result retained = instance.Call("S", Scalar.String("UTF-8 \u2603"));
                Require(retained.RequireCompleted().AsString() == "UTF-8 \u2603", "UTF-8 string round trip");
                Require(instance.Call("B", Scalar.Bool(true)).RequireCompleted().AsBool(), "bool round trip");
                Require(retained.Value.AsString() == "UTF-8 \u2603", "string survives next call");
                Require(instance.Call("N").RequireCompleted().Kind == ScalarKind.Null, "null reference result");
                Require(instance.Call("Wait").Status == ExecutionStatus.Suspended, "suspended status");
                Require(instance.Resume().RequireCompleted().AsInt() == 42, "resumed scalar result");
                Result error = instance.Call("Bad");
                Require(error.Status == ExecutionStatus.Failed && error.Line == 7 && error.SourceName == "boundary.nc", "runtime source coordinates");
                NeoCore.Unity.Resources.DisposeAll();
                Require(!instance.IsAlive, "resource cleanup invalidates managed handle");
                bool disposed = false;
                try { instance.Run(); } catch (ObjectDisposedException) { disposed = true; }
                Require(disposed, "disposed call rejected before native access");
            }
            bool rejected = false;
            try { using (NeoCore.Unity.Program.Compile("var dynamic = 1;", "reject.nc")) { } }
            catch (InvalidOperationException error) { rejected = error.Message.Contains("reject.nc:1:"); }
            Require(rejected, "typed frontend rejection and diagnostics");
            CheckCompileText();
            CheckSchemaExport();
            CheckHttpHeaders();
            CheckHttpStatus();
            CheckCallbackFailures();
            CheckPreparedGlobals();
            CheckLimitedRun();
            CheckCollectionTypes();
            CheckJobLoaderReentry();
            CheckMigratedBoundaries();
            CheckHostEvents();
            CheckScriptJson();
            CheckNullCollections();
            Console.WriteLine("NeoCore managed smoke passed: typed schema, events, values, closures, JSON, modules, images, vectors, budgets, ownership, callback failures, cleanup");
            return 0;
        }
        catch (Exception error) { Console.Error.WriteLine(error); return 1; }
        finally { NeoCore.Unity.Resources.DisposeAll(); }
    }
}
