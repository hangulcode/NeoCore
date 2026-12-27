const assert = require("assert");
const fs = require("fs");
const os = require("os");
const path = require("path");
const vm = require("vm");
const jsonc = require("jsonc-parser");
const { EventEmitter } = require("events");
const { PassThrough } = require("stream");
const { fileURLToPath, pathToFileURL } = require("url");

const root = path.resolve(__dirname, "..");
const manifest = JSON.parse(fs.readFileSync(path.join(root, "package.json"), "utf8"));
assert.deepStrictEqual(manifest.contributes.languages[0].extensions, [".nc"]);
assert(manifest.contributes.commands.some(item => item.command === "neoCore.restartLanguageServer"));
const debugContribution = manifest.contributes.debuggers[0];
assert.strictEqual(debugContribution.type, "neocore");
assert.strictEqual(debugContribution.configurationAttributes.launch.properties.libPath.default, undefined);
for (const config of debugContribution.initialConfigurations) assert.strictEqual(config.libPath, undefined);
for (const snippet of debugContribution.configurationSnippets) assert.strictEqual(snippet.body.libPath, undefined);
for (const grammar of manifest.contributes.grammars) JSON.parse(fs.readFileSync(path.join(root, grammar.path), "utf8"));
for (const snippet of manifest.contributes.snippets) JSON.parse(fs.readFileSync(path.join(root, snippet.path), "utf8"));

const extensionSource = fs.readFileSync(path.join(root, "src/extension.js"), "utf8");

function mockLanguageServer() {
  const timers = new Set();
  const child = new EventEmitter();
  child.stdin = new PassThrough();
  child.stdout = new PassThrough();
  child.stderr = new PassThrough();
  child.kill = () => {
    child.killed = true;
    child.emit("exit", null, "SIGKILL");
    child.emit("close", null, "SIGKILL");
  };
  const Client = vm.runInNewContext(extensionSource + "\nNeoCoreLanguageClient", {
    module: {}, Buffer, process,
    require: name => name === "vscode" ? {} : name === "child_process" ? { spawn: () => child } : require(name),
    setTimeout: callback => { timers.add(callback); return callback; },
    clearTimeout: callback => timers.delete(callback)
  });
  const client = new Client("neocore", root, ["--lsp"]);
  const failures = [];
  assert(client.start(message => failures.push(message)));
  return { client, child, timers, failures };
}

async function checkLanguageServerShutdown() {
  const pipeError = Object.assign(new Error("write EPIPE"), { code: "EPIPE" });
  {
    const { client, child, timers, failures } = mockLanguageServer();
    const pending = client.request("textDocument/hover", {});
    child.stdin.emit("error", pipeError);
    assert.strictEqual(await pending, undefined);
    assert.strictEqual(client.notify("exit", {}), false);
    child.emit("exit", 1);
    assert.strictEqual(failures.length, 0);
    const tail = Buffer.from("schema 한");
    child.stderr.write("x".repeat(10000));
    child.stderr.write(tail.subarray(0, -1));
    child.stderr.end(tail.subarray(-1));
    child.emit("close", 1);
    child.stdin.emit("error", pipeError);
    assert.strictEqual(failures.length, 1);
    assert(failures[0].length < 2200 && failures[0].endsWith(tail.toString()));
    await client.dispose();
    assert(!child.killed);
    assert.strictEqual(timers.size, 0);
  }
  {
    const { child, failures, timers } = mockLanguageServer();
    child.emit("error", new Error("spawn neocore EACCES"));
    child.emit("close", -1);
    assert.strictEqual(failures.length, 1);
    assert(failures[0].includes("spawn neocore EACCES"));
    assert.strictEqual(timers.size, 0);
  }
  for (const timeout of [false, true]) {
    const { child, failures, timers } = mockLanguageServer();
    if (timeout) {
      const [expire] = timers;
      timers.delete(expire);
      expire();
    } else {
      const body = JSON.stringify({ jsonrpc: "2.0", id: 1, error: { code: -32602, message: "invalid options" } });
      child.stdout.write(`Content-Length: ${Buffer.byteLength(body)}\r\n\r\n${body}`);
    }
    await new Promise(setImmediate);
    assert(child.stdin.destroyed);
    const [kill] = timers;
    kill();
    assert.strictEqual(timers.size, 0);
    assert.strictEqual(failures.length, 1);
    assert(failures[0].includes(timeout ? "initialize" : "invalid options"), failures[0]);
  }
  {
    const { client, child, timers } = mockLanguageServer();
    child.stdin.write = () => { throw pipeError; };
    const stopped = client.dispose();
    assert(child.stdin.destroyed);
    child.emit("exit", 1);
    child.emit("close", 1);
    await stopped;
    assert.strictEqual(timers.size, 0);
  }
  {
    const { client, child, timers } = mockLanguageServer();
    function readMessage() {
      const frame = child.stdin.read().toString();
      return JSON.parse(frame.slice(frame.indexOf("\r\n\r\n") + 4));
    }
    function reply(request, result) {
      const body = JSON.stringify({ jsonrpc: "2.0", id: request.id, result });
      child.stdout.write(`Content-Length: ${Buffer.byteLength(body)}\r\n\r\n${body}`);
    }
    reply(readMessage(), { capabilities: {} });
    const stopped = client.dispose();
    assert.strictEqual(client.dispose(), stopped);
    const shutdown = readMessage();
    assert.strictEqual(shutdown.method, "shutdown");
    reply(shutdown, null);
    await new Promise(setImmediate);
    assert.strictEqual(readMessage().method, "exit");
    assert(child.stdin.writableEnded);
    assert(!child.killed);
    assert.strictEqual(timers.size, 1);
    const [expire] = timers;
    expire();
    await stopped;
    assert(child.killed);
    assert.strictEqual(timers.size, 0);
  }
}

async function checkLaunchEdits(create, launchPath, vscode, template) {
  const save = text => fs.writeFileSync(launchPath, text);
  const read = () => fs.readFileSync(launchPath, "utf8");
  async function check(before, expected, count) {
    save(before);
    await create();
    assert.strictEqual(read(), expected);
    const errors = [];
    const value = jsonc.parse(expected.replace(/^\uFEFF/, ""), errors, { allowTrailingComma: true });
    assert.deepStrictEqual(errors, []);
    assert.strictEqual(value.configurations.length, count);
    assert.deepStrictEqual(value.configurations[count - 1], template);
    await create();
    assert.strictEqual(read(), expected, "creating the same configuration twice must not rewrite the file");
  }

  // 주석처럼 보이는 문자열, 쉼표가 든 주석, 중첩된 키와 큰 정수는 그대로 남아야 한다.
  const head = '\uFEFF/*\r\n * Launch settings\r\n */\r\n{\r\n\t// project\r\n\t"configurations": [\r\n';
  const entry = '\t\t{"name":"Other", "url":"https://server/*x*/", "id":9007199254740993}';
  const end = '\t],\r\n\t"other": {"configurations": []},\r\n}\r\n';
  const added = JSON.stringify(template, null, "\t").split("\n").map(line => "\t\t" + line).join("\r\n");
  for (const comma of ["", ","]) {
    const note = ' // keep this entry, ]\r\n\t\t/* , */\r\n';
    await check(head + entry + comma + note + end,
      head + entry + "," + note + added + comma + "\r\n" + end, 2);
  }
  await check(head + '\t\t// empty\r\n' + end, head + '\t\t// empty\r\n' + added + '\r\n' + end, 1);
  const compact = JSON.stringify(template);
  await check('{"configurations":[]}', '{"configurations":[' + compact + ']}', 1);
  await check('{"configurations":[{}]/*keep*/}', '{"configurations":[{},' + compact + ']/*keep*/}', 2);
  await check('{"version":"0.2.0",}', '{"version":"0.2.0","configurations":[' + compact + '],}', 1);
  const property = '    "configurations": ' + JSON.stringify([template], null, 4).replace(/\n/g, "\n    ");
  await check('{\n    "compounds": [] // keep\n}', '{\n    "compounds": [], // keep\n' + property + '\n}', 1);

  const existing = '\uFEFF{ /*keep*/ "configurations": [{"name":"Debug NeoCore","type":"neocore","libPath":"Lib"},] }';
  save(existing);
  await create();
  assert.strictEqual(read(), existing);

  for (const original of [
    "", "[]", "null", "{ // unfinished", '{"configurations":[}', '{"configurations":null}',
    '{"configurations":{"name":"Keep"}}', '{"configurations":[false]}',
    '{"configurations":[],"configurations":[]}', '{"configurations":[]} // ok\n @'
  ]) {
    save(original);
    await assert.rejects(create(), /Could not update launch\.json/);
    assert.strictEqual(read(), original);
  }

  const invalidUtf8 = Buffer.from([0x7b, 0x2f, 0x2a, 0xff, 0x2a, 0x2f, 0x7d]);
  save(invalidUtf8);
  await assert.rejects(create(), /UTF-8/);
  assert.deepStrictEqual(fs.readFileSync(launchPath), invalidUtf8);

  const dirty = { uri: vscode.Uri.file(launchPath), isDirty: true };
  vscode.workspace.textDocuments.push(dirty);
  try {
    save("{}");
    await assert.rejects(create(), /unsaved changes/);
    assert.strictEqual(read(), "{}");
  } finally {
    vscode.workspace.textDocuments.pop();
  }
}

async function run(executable) {
  await checkLanguageServerShutdown();
  const directory = fs.mkdtempSync(path.join(os.tmpdir(), "neocore-extension-"));
  const sourcePath = path.join(directory, "sample.nc");
  const source = "import math;\nfloat value=1.0;\nprint(math.sqrt(value));\nstruct Row {int id;};\n";
  fs.writeFileSync(sourcePath, source);
  const uri = (text) => ({ fsPath: fileURLToPath(text), toString: () => text });
  const document = { languageId: "neocore", uri: uri(pathToFileURL(sourcePath).toString()), version: 1, getText: () => source };
  const otherPath = path.join(directory, "other.nc");
  const otherSource = "int a=missingA;\nint b=missingB;\n";
  fs.writeFileSync(otherPath, otherSource);
  const other = { ...document, uri: uri(pathToFileURL(otherPath).toString()), getText: () => otherSource };
  const collections = [];
  const messages = (doc) => collections.flatMap(collection =>
    Array.from(collection.get(doc.uri.toString()) || [], diagnostic => diagnostic.message));
  const providers = {};
  const commands = {};
  const settings = { languageServerPath: executable, debugAdapterPath: executable, maxDiagnostics: 7 };
  const notifications = [];
  const opened = [];
  const noop = () => ({ dispose() {} });
  const vscode = {
    workspace: {
      isTrusted: true,
      workspaceFolders: [{ uri: uri(pathToFileURL(directory).toString()) }],
      textDocuments: [document, other],
      getConfiguration: () => ({ get: (key, fallback) => settings[key] ?? fallback }),
      onDidChangeConfiguration: handler => { providers.configuration = handler; return noop(); },
      createFileSystemWatcher: pattern => {
        assert.strictEqual(pattern, "**/*.nc");
        return {
          onDidCreate: handler => { providers.created = handler; return noop(); },
          onDidChange: handler => { providers.changed = handler; return noop(); },
          onDidDelete: handler => { providers.deleted = handler; return noop(); },
          dispose() {}
        };
      },
      onDidOpenTextDocument: handler => { providers.open = handler; return noop(); },
      onDidChangeTextDocument: handler => { providers.change = handler; return noop(); },
      onDidCloseTextDocument: handler => { providers.close = handler; return noop(); }
    },
    window: {
      activeTextEditor: { document }, showTextDocument: noop, showInformationMessage: noop,
      showErrorMessage: (message) => { throw new Error(message); }
    },
    commands: { registerCommand: (name, handler) => { commands[name] = handler; return noop(); }, executeCommand: (...args) => opened.push(args) },
    languages: {
      createDiagnosticCollection: () => {
        const diagnostics = new Map();
        collections.push(diagnostics);
        return {
          set: (key, values) => diagnostics.set(key.toString(), values),
          delete: key => diagnostics.delete(key.toString()),
          clear: () => diagnostics.clear(),
          dispose() {}
        };
      },
      registerCompletionItemProvider: (_, provider, ...triggers) => {
        assert.deepStrictEqual(triggers, [".", '"', "'"]);
        providers.completion = provider;
        return noop();
      },
      registerSignatureHelpProvider: (_, provider) => { providers.signature = provider; return noop(); },
      registerHoverProvider: (_, provider) => { providers.hover = provider; return noop(); },
      registerDefinitionProvider: (_, provider) => { providers.definition = provider; return noop(); },
      registerDocumentSymbolProvider: (_, provider) => {
        assert.strictEqual(providers.symbols, undefined);
        providers.symbols = provider;
        return { dispose() { delete providers.symbols; } };
      }
    },
    debug: {
      registerDebugConfigurationProvider: (_, provider) => { providers.debug = provider; return noop(); },
      registerDebugAdapterDescriptorFactory: (_, provider) => { providers.adapter = provider; return noop(); },
      onDidStartDebugSession: handler => { providers.start = handler; return noop(); },
      onDidReceiveDebugSessionCustomEvent: handler => { providers.debugEvent = handler; return noop(); }
    },
    Uri: { parse: uri, file: (file) => uri(pathToFileURL(file).toString()) },
    CompletionItemKind: { Text: 0 }, DiagnosticSeverity: { Error: 0 },
    CompletionItem: class { constructor(label, kind) { this.label = label; this.kind = kind; } },
    Range: class { constructor(...args) { this.args = args; } },
    Location: class { constructor(uri, range) { Object.assign(this, { uri, range }); } },
    DocumentSymbol: class {
      constructor(name, detail, kind, range, selectionRange) {
        Object.assign(this, { name, detail, kind, range, selectionRange, children: [] });
      }
    },
    Diagnostic: class { constructor(range, message, severity) { Object.assign(this, { range, message, severity }); } },
    SignatureHelp: class {},
    SignatureInformation: class { constructor(label) { this.label = label; } },
    ParameterInformation: class { constructor(label) { this.label = label; } },
    MarkdownString: class { constructor(value) { this.value = value; } },
    Hover: class { constructor(contents) { this.contents = contents; } },
    DebugAdapterExecutable: class { constructor(command, args, options) { Object.assign(this, { command, args, options }); } }
  };
  const moduleObject = { exports: {} };
  const children = [];
  const spawned = [];
  const failed = new Set();
  const childProcess = { ...require("child_process"), spawn(...args) {
    spawned.push(args);
    const child = require("child_process").spawn(...args);
    child.finished = new Promise(resolve => child.once("close", resolve));
    children.push(child);
    return child;
  } };
  const sandbox = {
    module: moduleObject,
    require: (name) => name === "vscode" ? vscode : name === "child_process" ? childProcess : require(name),
    Buffer, process, setTimeout, clearTimeout, console
  };
  vm.runInNewContext(extensionSource, sandbox);
  try {
    moduleObject.exports.activate({ extensionPath: root, subscriptions: [] });
    const items = await providers.completion.provideCompletionItems(document, { line: 2, character: 13 });
    assert(items.some((item) => item.label === "sqrt"), JSON.stringify(items));
    assert.strictEqual(items.find((item) => item.label === "sqrt").kind, 2);
    const help = await providers.signature.provideSignatureHelp(document, { line: 2, character: 16 });
    assert(help && help.signatures[0].label.includes("float math.sqrt"));
    const hover = await providers.hover.provideHover(document, { line: 2, character: 13 });
    assert(hover && hover.contents.value.includes("float math.sqrt"));
    const definition = () => providers.definition.provideDefinition(document, { line: 2, character: 18 });
    const symbols = () => providers.symbols.provideDocumentSymbols(document);
    const target = await definition();
    assert.strictEqual(target.uri.toString(), document.uri.toString());
    assert.deepStrictEqual(target.range.args, [1, 6, 1, 11]);
    assert.strictEqual(await providers.definition.provideDefinition(document, { line: 2, character: 13 }), undefined);
    const outline = await symbols();
    assert.strictEqual(outline.length, 2);
    assert.strictEqual(outline[0].name, "value");
    assert.strictEqual(outline[0].kind, 12);
    assert.deepStrictEqual(outline[0].selectionRange.args, target.range.args);
    assert.strictEqual(outline[1].kind, 22);
    assert.strictEqual(outline[1].children[0].name, "id");
    assert.strictEqual(outline[1].children[0].kind, 7);
    assert.deepStrictEqual(outline[1].children[0].selectionRange.args, [3, 16, 3, 18]);
    const onSave = providers.hover.provideHover(document, { line: 2, character: 13 });
    providers.changed(document.uri);
    assert((await onSave).contents.value.includes("float math.sqrt"));
    const oldDefinition = definition();
    const oldSymbols = symbols();
    const obsolete = providers.hover.provideHover(document, { line: 2, character: 13 });
    function replaceMethod(text, oldLength) {
      ++document.version;
      providers.change({ document, contentChanges: [{ rangeOffset: source.indexOf("sqrt"), text, range: {
        start: { line: 2, character: 11 }, end: { line: 2, character: 11 + oldLength }
      } }] });
    }
    replaceMethod("sin", 4);
    assert.strictEqual(await obsolete, undefined);
    assert.strictEqual(await oldDefinition, undefined);
    assert.strictEqual((await oldSymbols).length, 0);
    const updated = await providers.hover.provideHover(document, { line: 2, character: 12 });
    assert(updated && updated.contents.value.includes("math.sin("));
    replaceMethod("sqrt", 3);

    const library = path.join(directory, "external.nc");
    const libraryUri = vscode.Uri.file(library);
    const text = "import external; print(external.Get().len());";
    const main = { ...document, uri: vscode.Uri.file(path.join(directory, "use.nc")), getText: () => text };
    const members = () => providers.completion.provideCompletionItems(main, { line: 0, character: text.indexOf(".len") + 1 });
    providers.open(main);
    assert.strictEqual((await members()).length, 0);
    fs.writeFileSync(library, 'public string Get(){return "a";}');
    providers.created(libraryUri);
    assert((await members()).some(item => item.label === "trim"));
    const imported = await providers.definition.provideDefinition(main, { line: 0, character: text.indexOf("Get") });
    assert.strictEqual(path.relative(library, imported.uri.fsPath), "");
    assert.deepStrictEqual(imported.range.args, [0, 14, 0, 17]);
    const stale = members();
    fs.writeFileSync(library, "public list<int> Get(){return [1];}");
    providers.changed(libraryUri);
    assert.strictEqual((await stale).length, 0);
    assert((await members()).some(item => item.label === "append"));
    fs.unlinkSync(library);
    providers.deleted(libraryUri);
    assert.strictEqual((await members()).length, 0);
    providers.close(main);
    function resolveConfig(workspace, input) {
      const config = providers.debug.resolveDebugConfiguration(workspace, input);
      const values = {
        file: vscode.window.activeTextEditor.document.uri.fsPath,
        workspaceFolder: workspace?.uri.fsPath || "",
        workspaceFolderBasename: workspace ? path.basename(workspace.uri.fsPath) : ""
      };
      for (const [key, text] of Object.entries(config)) {
        if (typeof text === "string") {
          config[key] = text.replace(/\$\{(file|workspaceFolder|workspaceFolderBasename)\}/g, (_, name) => values[name]);
        }
      }
      return providers.debug.resolveDebugConfigurationWithSubstitutedVariables(workspace, config);
    }
    const config = resolveConfig(vscode.workspace.workspaceFolders[0], {
      type: "neocore", request: "launch", program: sourcePath, adapterPath: executable, cwd: directory
    });
    assert.strictEqual(config.program, sourcePath);
    const adapter = providers.adapter.createDebugAdapterDescriptor({ workspaceFolder: vscode.workspace.workspaceFolders[0], configuration: config });
    assert.strictEqual(adapter.command, executable);
    assert.deepStrictEqual(Array.from(adapter.args), ["--dap"]);
    settings.lowercasePaths = false;
    const exact = providers.adapter.createDebugAdapterDescriptor({ workspaceFolder: vscode.workspace.workspaceFolders[0], configuration: config });
    assert.deepStrictEqual(Array.from(exact.args), ["--dap", "--preserve-path-case"]);
    delete settings.lowercasePaths;

    const folder = vscode.workspace.workspaceFolders[0];
    const resolveLaunch = (workspace, program, cwd) => resolveConfig(workspace, {
      type: "neocore", request: "launch", adapterPath: executable, program, cwd
    });
    const src = path.join(directory, "src");
    fs.mkdirSync(src);
    const entry = path.join(src, "sample.nc");
    fs.writeFileSync(entry, source);
    assert.strictEqual(resolveLaunch(folder, "src/sample.nc", "${workspaceFolder}").program, entry);
    assert.strictEqual(resolveLaunch(folder, "sample.nc").program, sourcePath);
    const nested = resolveLaunch(folder, "sample.nc", "src");
    assert.strictEqual(nested.program, entry);
    assert.strictEqual(nested.cwd, src);
    assert.strictEqual(nested.libPath, undefined);
    assert.strictEqual(resolveConfig(folder, {}).libPath, undefined);
    assert.strictEqual(resolveConfig(undefined, {}).libPath, undefined);

    // 자동 생성한 설정은 일반 검색 순서를 따르고, 기존 설정의 명시적 경로는 보존한다.
    const launchPath = path.join(directory, ".vscode", "launch.json");
    await commands["neoCore.createLaunchConfig"]();
    const launch = JSON.parse(fs.readFileSync(launchPath, "utf8"));
    assert.strictEqual(launch.configurations.length, 1);
    assert.strictEqual(launch.configurations[0].libPath, undefined);
    const template = { ...launch.configurations[0] };
    launch.configurations[0].libPath = "${workspaceFolder}/Lib";
    fs.writeFileSync(launchPath, JSON.stringify(launch));
    await commands["neoCore.createLaunchConfig"]();
    const existing = JSON.parse(fs.readFileSync(launchPath, "utf8")).configurations;
    assert.strictEqual(existing.length, 1);
    assert.strictEqual(path.normalize(resolveConfig(folder, existing[0]).libPath), path.join(directory, "Lib"));
    await checkLaunchEdits(commands["neoCore.createLaunchConfig"], launchPath, vscode, template);
    assert.strictEqual(resolveConfig(folder, { ...config, libPath: "shared" }).libPath, "shared");
    assert.strictEqual(resolveLaunch(folder, sourcePath, "src").program, sourcePath);
    assert.strictEqual(resolveLaunch(undefined, "sample.nc", src).program, entry);
    assert.strictEqual(resolveLaunch(undefined, sourcePath).cwd, directory);
    assert.throws(() => resolveLaunch(undefined, "sample.nc"), /workspace folder or an absolute cwd/);
    assert.throws(() => resolveLaunch(folder, "missing.nc", "src"),
      error => error.message === "NeoCore file not found: " + path.join(src, "missing.nc"));

    const literal = path.join(src, "cost${workspaceFolderBasename}.nc");
    fs.writeFileSync(literal, source);
    fs.writeFileSync(path.join(src, "cost" + path.basename(directory) + ".nc"), "print(999);");
    vscode.window.activeTextEditor = { document: { ...document, uri: vscode.Uri.file(literal) } };
    try {
      assert.strictEqual(resolveLaunch(folder, "${file}", "${workspaceFolder}").program, literal);
      assert.strictEqual(resolveConfig(folder, {}).program, literal);
      assert.strictEqual(resolveLaunch(folder, "${fileBasename}", "src").program, literal);
      assert.strictEqual(resolveLaunch(folder, "${relativeFile}").program, literal);
      assert.strictEqual(resolveLaunch(folder, "${fileBasenameNoExtension}${fileExtname}", "${relativeFileDirname}").program, literal);
    } finally {
      vscode.window.activeTextEditor = { document };
    }

    const special = path.join(directory, "project$&-${file}");
    const specialFile = path.join(special, "cost$&-$$.nc");
    fs.mkdirSync(special);
    fs.writeFileSync(specialFile, source);
    const specialFolder = { uri: vscode.Uri.file(special) };
    vscode.window.activeTextEditor = { document: { ...document, uri: vscode.Uri.file(specialFile) } };
    try {
      const active = resolveLaunch(specialFolder, "${file}", "${workspaceFolder}");
      assert.strictEqual(active.program, specialFile);
      assert.strictEqual(active.cwd, special);
      assert.strictEqual(resolveLaunch(specialFolder, "${fileBasename}", "${fileDirname}").program, specialFile);
      assert.strictEqual(resolveLaunch(specialFolder, "${relativeFile}").program, specialFile);
      const descriptor = providers.adapter.createDebugAdapterDescriptor({ workspaceFolder: specialFolder, configuration: active });
      assert.strictEqual(descriptor.options.cwd, special);
      const explicit = resolveLaunch(specialFolder, "${workspaceFolder}/cost$&-$$.nc");
      assert.strictEqual(path.normalize(explicit.program), specialFile);
      assert.strictEqual(resolveConfig(specialFolder, {}).program, specialFile);
    } finally {
      vscode.window.activeTextEditor = { document };
    }

    assert(commands["neoCore.createLaunchConfig"] && commands["neoCore.openSettings"]);
    assert(collections.some(collection => collection.has(document.uri.toString())));
    assert.deepStrictEqual(messages(document), []);
    const errors = messages(other);
    assert.strictEqual(errors.length, 2, JSON.stringify(errors));
    assert(errors.every(message => message.includes("unknown variable")), JSON.stringify(errors));
    const session = { type: "neocore" };
    providers.start(session);
    assert.deepStrictEqual(messages(other), errors);
    providers.debugEvent({ session, event: "neoCoreCompileError", body: {
      source: { path: otherPath }, line: 1, column: 1, message: "debug compile error"
    } });
    providers.start({ type: "other" });
    assert.deepStrictEqual(messages(other).sort(), [...errors, "debug compile error"].sort());
    providers.start(session);
    await providers.hover.provideHover(document, { line: 2, character: 13 });
    assert.deepStrictEqual(messages(other), errors);

    const compileError = { session, event: "neoCoreCompileError", body: { source: { path: sourcePath }, message: "outdated" } };
    providers.debugEvent(compileError);
    providers.change({ document });
    assert.deepStrictEqual(messages(document), []);
    providers.debugEvent(compileError);
    providers.close(document);
    assert.deepStrictEqual(messages(document), []);
    assert.deepStrictEqual(messages(other), errors);

    assert.throws(() => resolveConfig(undefined, { type: "neocore" }), /needs a program path/);
    for (const suffix of [".NC", ".Nc", ".nC", ".txt", ".nc.bak"]) {
      const program = path.join(directory, "ProgramCase" + suffix);
      fs.writeFileSync(program, source);
      const resolve = () => resolveConfig(vscode.workspace.workspaceFolders[0], { ...config, program });
      if (process.platform === "win32" && suffix.toLowerCase() === ".nc") {
        assert.strictEqual(resolve().program, program);
      } else {
        assert.throws(resolve, /requires a \.nc file/);
      }
    }
    assert.deepStrictEqual(Array.from(spawned[0][1]), ["--lsp", "--max-errors", "7"]);

    // 실제 서버의 오류 출력과 VS Code의 알림 버튼, 설정 변경을 함께 검사한다.
    vscode.window.showErrorMessage = (message, ...actions) => new Promise(resolve => {
      notifications.push({ message, actions, choose: resolve });
    });
    const changed = () => providers.configuration({ affectsConfiguration: key => key === "neoCore" });
    const position = { line: 2, character: 13 };
    const query = () => providers.hover.provideHover(document, position);
    const schema = path.join(directory, "absent schema.json");
    settings.hostSchema = schema;
    settings.hostImplementation = "fake.nc";
    settings.resourceRoot = "game data";
    changed();
    assert.deepStrictEqual(Array.from(spawned[1][1]), ["--lsp", "--max-errors", "7", "--host", schema,
      "--host-impl", path.join(directory, "fake.nc"), "--resource-root", path.join(directory, "game data")]);
    delete settings.hostImplementation;
    delete settings.resourceRoot;
    const first = children[1];
    failed.add(first);
    const pending = query();
    assert.strictEqual(await first.finished, 2);
    assert.strictEqual(await pending, undefined);
    assert.strictEqual(notifications.length, 1);
    assert(notifications[0].message.includes("cannot read text file"), notifications[0].message);
    assert(notifications[0].message.includes(path.basename(schema)));
    assert.deepStrictEqual(notifications[0].actions, ["Open Settings", "Retry"]);
    assert.deepStrictEqual(messages(other), []);
    assert.strictEqual(await query(), undefined);
    assert.strictEqual((await providers.completion.provideCompletionItems(document, position)).length, 0);
    assert.strictEqual(await providers.signature.provideSignatureHelp(document, position), undefined);
    assert.strictEqual(await definition(), undefined);
    assert.strictEqual(providers.symbols, undefined);
    assert.strictEqual(spawned.length, 2);
    assert.strictEqual(notifications.length, 1);

    fs.writeFileSync(schema, "{}");
    notifications[0].choose("Retry");
    await new Promise(setImmediate);
    assert.strictEqual(spawned.length, 3);
    failed.add(children[2]);
    assert.strictEqual(await children[2].finished, 2);
    assert.strictEqual(notifications.length, 2);
    assert(notifications[1].message.includes("missing host schema field: version"), notifications[1].message);
    notifications[1].choose("Open Settings");
    await new Promise(setImmediate);
    assert.deepStrictEqual(opened, [["workbench.action.openSettings", "neoCore"]]);
    assert.strictEqual(spawned.length, 3);

    document.getText = () => source + "int unsaved=42;\n";
    ++document.version;
    providers.change({ document });
    delete settings.hostSchema;
    settings.lowercasePaths = false;
    changed();
    assert.deepStrictEqual(Array.from(spawned[3][1]), ["--lsp", "--max-errors", "7", "--preserve-path-case"]);
    delete settings.lowercasePaths;
    assert((await query()).contents.value.includes("math.sqrt("));
    assert((await symbols()).some(item => item.name === "unsaved"));
    assert.strictEqual(spawned.length, 4);
    assert.strictEqual(notifications.length, 2);

    settings.languageServerPath = path.join(directory, "missing-executable");
    changed();
    assert.strictEqual(notifications.length, 3);
    assert(notifications[2].message.includes(settings.languageServerPath));
    assert.strictEqual(await query(), undefined);
    assert.strictEqual(spawned.length, 4);
    assert.strictEqual(notifications.length, 3);
    settings.languageServerPath = executable;
    changed();
    notifications[2].choose("Retry"); // 이전 설정의 알림이 새 서버를 중단하면 안 된다.
    assert((await symbols()).some(item => item.name === "unsaved"));
    assert.strictEqual(spawned.length, 5);
    assert.strictEqual(notifications.length, 3);

    // 초기화된 서버가 예기치 않게 끝나면 종료 코드가 0이어도 사용자가 직접 복구할 수 있다.
    children[4].stdin.end();
    assert.strictEqual(await children[4].finished, 0);
    assert.strictEqual(notifications.length, 4);
    assert(notifications[3].message.includes("stopped unexpectedly"));
    notifications[3].choose(undefined);
    assert.strictEqual(await query(), undefined);
    assert.strictEqual(spawned.length, 5);
    commands["neoCore.restartLanguageServer"]();
    assert((await query()).contents.value.includes("math.sqrt("));
    assert.strictEqual(spawned.length, 6);
    assert.strictEqual(notifications.length, 4);
    providers.configuration({ affectsConfiguration: () => false });
    assert.strictEqual(spawned.length, 6);

    // 작업 폴더 기준 설정은 디버거의 cwd와 무관하다. launch.json의 명시적인 값은 유지한다.
    const shared = path.join(directory, "shared files");
    fs.mkdirSync(shared);
    fs.writeFileSync(path.join(shared, "external.nc"), 'public string Get(){return "shared";}');
    settings.libPath = "shared files";
    const useShared = resolveConfig(folder, { ...config, cwd: "src" });
    assert.strictEqual(useShared.libPath, shared);
    assert.strictEqual(resolveConfig(folder, {}).libPath, shared);
    assert.strictEqual(resolveConfig(folder, { ...config, libPath: "other" }).libPath, "other");
    assert.strictEqual(resolveConfig(folder, { ...config, libPath: "" }).libPath, "");
    changed();
    assert.deepStrictEqual(Array.from(spawned[6][1]), ["--lsp", "--max-errors", "7", "--lib-path", shared]);
    providers.open(main);
    assert((await members()).some(item => item.label === "trim"));
    const fromShared = await providers.definition.provideDefinition(main, { line: 0, character: text.indexOf("Get") });
    assert.strictEqual(path.relative(path.join(shared, "external.nc"), fromShared.uri.fsPath), "");
    providers.close(main);

    if (process.argv[3]) {
      // 실제 언어 서버가 준 문자열 편집 범위와 따옴표 입력 신호를 양방향으로 확인한다.
      settings.hostSchema = path.join(directory, "events.json");
      require("child_process").execFileSync(process.argv[3], ["--write", settings.hostSchema]);
      changed();
      const prefix = 'this.AddEvent("';
      const call = prefix + 'On Old", fn(int v)->void{});';
      const eventDoc = { ...document, uri: vscode.Uri.file(path.join(directory, "events.nc")), getText: () => call };
      providers.open(eventDoc);
      const atQuote = character => providers.completion.provideCompletionItems(
        eventDoc, { line: 0, character }, undefined, { triggerCharacter: '"' });
      const candidates = await atQuote(prefix.length);
      const click = candidates.find(item => item.label === "OnClick");
      assert(click && click.kind === 22 && click.detail === "fn(int) -> void", JSON.stringify(candidates));
      assert.strictEqual(click.insertText, "OnClick");
      assert.deepStrictEqual(click.range.args, [0, prefix.length, 0, prefix.length + "On Old".length]);
      assert.strictEqual((await atQuote(call.lastIndexOf('"') + 1)).length, 0);
      providers.close(eventDoc);
    }
    settings.hostSchema = "schema.json";
    settings.hostImplementation = "${workspaceFolder}/fake.nc";
    settings.resourceRoot = "game data";
    const withHost = providers.adapter.createDebugAdapterDescriptor({ workspaceFolder: folder, configuration: useShared });
    assert.deepStrictEqual(Array.from(withHost.args), ["--dap", "--host", path.join(directory, "schema.json"),
      "--host-impl", path.join(directory, "fake.nc"), "--resource-root", path.join(directory, "game data")]);
    assert.strictEqual(withHost.options.cwd, path.join(directory, "src"));
  } finally {
    await moduleObject.exports.deactivate();
    await Promise.all(children.map(child => child.finished));
    fs.rmSync(directory, { recursive: true, force: true });
  }
  assert.strictEqual(providers.symbols, undefined);
  assert.strictEqual(notifications.length, 4, "normal shutdown must stay silent");
  for (const child of children) {
    assert.strictEqual(child.exitCode, failed.has(child) ? 2 : 0, "unexpected language server exit");
    assert.strictEqual(child.signalCode, null);
    assert(!child.killed);
  }
}

if (process.argv[2]) {
  process.exitCode = 1;
  run(path.resolve(process.argv[2])).then(() => {
    console.log("NeoCore extension regression passed");
    process.exitCode = 0;
  }, (error) => console.error(error));
} else {
  console.log("NeoCore extension manifest and resources passed; supply neocore to test the language/debug adapters");
}
