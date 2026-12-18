const assert = require("assert");
const fs = require("fs");
const os = require("os");
const path = require("path");
const vm = require("vm");
const { fileURLToPath, pathToFileURL } = require("url");

const root = path.resolve(__dirname, "..");
const manifest = JSON.parse(fs.readFileSync(path.join(root, "package.json"), "utf8"));
assert.deepStrictEqual(manifest.contributes.languages[0].extensions, [".nc"]);
assert.strictEqual(manifest.contributes.debuggers[0].type, "neocore");
for (const grammar of manifest.contributes.grammars) JSON.parse(fs.readFileSync(path.join(root, grammar.path), "utf8"));
for (const snippet of manifest.contributes.snippets) JSON.parse(fs.readFileSync(path.join(root, snippet.path), "utf8"));

async function run(executable) {
  const directory = fs.mkdtempSync(path.join(os.tmpdir(), "neocore-extension-"));
  const sourcePath = path.join(directory, "sample.nc");
  const source = "import math;\nfloat value=1.0;\nprint(math.sqrt(value));\n";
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
  const noop = () => ({ dispose() {} });
  const vscode = {
    workspace: {
      isTrusted: true,
      workspaceFolders: [{ uri: uri(pathToFileURL(directory).toString()) }],
      textDocuments: [document, other],
      getConfiguration: () => ({ get: (key, fallback) => key.endsWith("Path") ? executable : key === "maxDiagnostics" ? 7 : fallback }),
      onDidChangeConfiguration: noop,
      onDidOpenTextDocument: noop,
      onDidChangeTextDocument: handler => { providers.change = handler; return noop(); },
      onDidCloseTextDocument: handler => { providers.close = handler; return noop(); }
    },
    window: { activeTextEditor: { document }, showErrorMessage: (message) => { throw new Error(message); } },
    commands: { registerCommand: (name, handler) => { commands[name] = handler; return noop(); }, executeCommand: noop },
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
      registerCompletionItemProvider: (_, provider) => { providers.completion = provider; return noop(); },
      registerSignatureHelpProvider: (_, provider) => { providers.signature = provider; return noop(); },
      registerHoverProvider: (_, provider) => { providers.hover = provider; return noop(); }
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
  const childProcess = { ...require("child_process"), spawn(...args) {
    spawned.push(args);
    const child = require("child_process").spawn(...args);
    children.push(child);
    return child;
  } };
  const sandbox = {
    module: moduleObject,
    require: (name) => name === "vscode" ? vscode : name === "child_process" ? childProcess : require(name),
    Buffer, process, setTimeout, clearTimeout, console
  };
  vm.runInNewContext(fs.readFileSync(path.join(root, "src/extension.js"), "utf8"), sandbox);
  try {
    moduleObject.exports.activate({ extensionPath: root, subscriptions: [] });
    const items = await providers.completion.provideCompletionItems(document, { line: 2, character: 13 });
    assert(items.some((item) => item.label === "sqrt"), JSON.stringify(items));
    assert.strictEqual(items.find((item) => item.label === "sqrt").kind, 2);
    const help = await providers.signature.provideSignatureHelp(document, { line: 2, character: 16 });
    assert(help && help.signatures[0].label.includes("float math.sqrt"));
    const hover = await providers.hover.provideHover(document, { line: 2, character: 13 });
    assert(hover && hover.contents.value.includes("float math.sqrt"));
    const config = providers.debug.resolveDebugConfiguration(vscode.workspace.workspaceFolders[0], {
      type: "neocore", request: "launch", program: sourcePath, adapterPath: executable, cwd: directory
    });
    assert.strictEqual(config.program, sourcePath);
    const adapter = providers.adapter.createDebugAdapterDescriptor({ workspaceFolder: vscode.workspace.workspaceFolders[0], configuration: config });
    assert.strictEqual(adapter.command, executable);
    assert.strictEqual(adapter.args[0], "--dap");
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

    assert.throws(() => providers.debug.resolveDebugConfiguration(undefined, { type: "neocore" }), /needs a program path/);
    for (const suffix of [".NC", ".Nc", ".nC", ".txt", ".nc.bak"]) {
      const program = path.join(directory, "ProgramCase" + suffix);
      fs.writeFileSync(program, source);
      const resolve = () => providers.debug.resolveDebugConfiguration(vscode.workspace.workspaceFolders[0], { ...config, program });
      if (process.platform === "win32" && suffix.toLowerCase() === ".nc") {
        assert.strictEqual(resolve().program, program);
      } else {
        assert.throws(resolve, /requires a \.nc file/);
      }
    }
    assert.deepStrictEqual(Array.from(spawned[0][1]), ["--lsp", "--max-errors", "7"]);
  } finally {
    moduleObject.exports.deactivate();
    await Promise.all(children.map((child) => child.exitCode !== null ? Promise.resolve() : new Promise((resolve) => {
      const timer = setTimeout(() => child.kill(), 2000);
      child.once("exit", () => { clearTimeout(timer); resolve(); });
    })));
    fs.rmSync(directory, { recursive: true, force: true });
  }
}

if (process.argv[2]) {
  run(path.resolve(process.argv[2])).then(() => console.log("NeoCore extension regression passed"), (error) => { console.error(error); process.exitCode = 1; });
} else {
  console.log("NeoCore extension manifest and resources passed; supply neocore to test the language/debug adapters");
}
