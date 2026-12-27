const fs = require("fs");
const fsp = require("fs/promises");
const path = require("path");
const { spawn } = require("child_process");
const vscode = require("vscode");

let lspDiagnostics;
let debugDiagnostics;
let languageClient;
let documentSymbols;
let languageServerGeneration = 0;

const launchPaths = ["program", "cwd", "libPath", "adapterPath"];

function resolveVariables(value, folder, protect = false) {
  if (!value || typeof value !== "string") {
    return value;
  }

  const workspaceFolder = folder ? folder.uri.fsPath : "";
  const editor = vscode.window.activeTextEditor;
  const file = editor ? editor.document.uri.fsPath : "";
  const paths = { workspaceFolder, file };
  if (protect && file) {
    const parsed = path.parse(file);
    const relative = workspaceFolder ? path.relative(workspaceFolder, file) : file;
    Object.assign(paths, {
      fileBasename: parsed.base,
      fileBasenameNoExtension: parsed.name,
      fileExtname: parsed.ext,
      fileDirname: parsed.dir,
      fileDirnameBasename: path.basename(parsed.dir),
      relativeFile: relative,
      relativeFileDirname: path.dirname(relative)
    });
  }
  if (protect && workspaceFolder) paths.workspaceFolderBasename = path.basename(workspaceFolder);
  return value.replace(/\$\{(\w+)\}/g, (match, key) => {
    if (!Object.prototype.hasOwnProperty.call(paths, key)) return match;
    const literal = paths[key];
    // 파일 경로에 올 수 없는 NUL로 실제 이름의 $만 가려 VS Code가 다시 치환하지 않게 한다.
    return protect ? literal.replaceAll("$", "\0") : literal;
  });
}

// 설정의 상대 경로는 디버거의 cwd가 바뀌어도 언어 서버와 같은 파일을 가리켜야 한다.
function projectPath(config, key, folder) {
  const value = resolveVariables(config.get(key, ""), folder);
  if (!value) return "";
  const active = vscode.window.activeTextEditor?.document.uri.fsPath;
  const base = folder?.uri.fsPath || (active && path.dirname(active));
  return base ? path.resolve(base, value) : value;
}

function addProjectOptions(args, config, folder) {
  if (!config.get("lowercasePaths", true)) args.push("--preserve-path-case");
  for (const [key, option] of [["hostSchema", "--host"], ["hostImplementation", "--host-impl"], ["resourceRoot", "--resource-root"]]) {
    const value = projectPath(config, key, folder);
    if (value) args.push(option, value);
  }
}

function findAdapterPath(context, folder) {
  const configured = vscode.workspace.getConfiguration("neoCore", folder?.uri).get("debugAdapterPath");
  if (configured) return resolveVariables(configured, folder);
  const roots = [folder?.uri.fsPath, path.resolve(context.extensionPath, "..", "..")].filter(Boolean);
  const name = process.platform === "win32" ? "neocore.exe" : "neocore";
  const candidates = roots.flatMap((root) => [
    path.join(root, "Build", "Windows", "bin", "x64", "Release", name),
    path.join(root, "Build", "Windows", "bin", "x64", "Debug", name),
    path.join(root, "Build", "neocore", "bin", "Release", name),
    path.join(root, "Build", "neocore", "bin", "Debug", name),
    path.join(root, "Build", "neocore", "bin", name),
    path.join(root, "build", "bin", name)
  ]);
  return candidates.find((candidate) => fs.existsSync(candidate));
}

function getLaunchTemplate() {
  return {
    type: "neocore",
    request: "launch",
    name: "Debug NeoCore",
    program: "${file}",
    cwd: "${workspaceFolder}"
  };
}

// 배열이나 객체의 끝에만 삽입한다. 기존 항목을 다시 직렬화하면 주석과 큰 정수의 원문이 사라진다.
function insertLaunchConfig(text, template) {
  const jsonc = require("jsonc-parser");
  const bom = text.startsWith("\uFEFF") ? "\uFEFF" : "";
  text = text.slice(bom.length);
  const errors = [];
  const root = jsonc.parseTree(text, errors, { allowTrailingComma: true });
  if (errors.length) {
    const { error, offset } = errors[0];
    const lines = text.slice(0, offset).split(/\r\n?|\n/);
    const column = lines.at(-1).length + 1;
    throw new Error(`${jsonc.printParseErrorCode(error)} at line ${lines.length}, column ${column}`);
  }
  if (root?.type !== "object") throw new Error("Expected a JSON object.");
  const properties = root.children.filter(p => p.children[0].value === "configurations");
  if (properties.length > 1) throw new Error("Found multiple configurations properties.");
  const configs = properties[0]?.children[1];
  if (configs) {
    if (configs.type !== "array" || configs.children.some(node => node.type !== "object")) {
      throw new Error("Expected configurations to be an array of objects.");
    }
    if (configs.children.some(node => jsonc.findNodeAtLocation(node, ["name"])?.value === template.name)) {
      return undefined;
    }
  }

  // 마지막 항목과 닫는 괄호 사이의 주석에 든 쉼표는 구분자가 아니다.
  const container = configs || root;
  const close = container.offset + container.length - 1;
  const last = container.children.at(-1);
  const end = last ? last.offset + last.length : container.offset + 1;
  const scanner = jsonc.createScanner(text, true);
  scanner.setPosition(end);
  const trailing = scanner.scan() === jsonc.SyntaxKind.CommaToken;
  // 머리말과 주석의 공백을 들여쓰기로 오인하지 않도록 실제 속성 위치를 사용한다.
  const lineStart = offset => Math.max(text.lastIndexOf("\n", offset), text.lastIndexOf("\r", offset)) + 1;
  const indentAt = offset => text.slice(lineStart(offset), offset).match(/^[ \t]*/)[0];
  const eol = text.slice(root.offset, root.offset + root.length).match(/\r\n?|\n/)?.[0];
  const first = root.children[0];
  const unit = (first && indentAt(first.offset).slice(indentAt(root.offset).length)) || "  ";
  const key = configs ? "" : (eol ? '"configurations": ' : '"configurations":');
  let extra = key + JSON.stringify(configs ? template : [template], null, eol ? unit : "");
  if (trailing) extra += ",";

  let insert = close;
  if (eol) {
    const ownLine = lineStart(close) + indentAt(close).length === close;
    const base = indentAt(ownLine ? close : container.offset);
    if (ownLine) insert = lineStart(close);
    extra = extra.split("\n").map(line => base + unit + line).join(eol);
    extra = ownLine ? extra + eol : eol + extra + eol + base;
  }

  // 기존 줄 끝 주석 앞에 구분자를 놓고 새 항목은 주석이 끝난 뒤에 쓴다.
  const comma = last && !trailing ? "," : "";
  return bom + text.slice(0, end) + comma + text.slice(end, insert) + extra + text.slice(insert);
}

async function createLaunchConfig() {
  const folder = vscode.workspace.workspaceFolders?.[0];
  if (!folder) {
    vscode.window.showErrorMessage("Open a workspace folder before creating a NeoCore launch config.");
    return;
  }

  const vscodeDir = path.join(folder.uri.fsPath, ".vscode");
  const launchPath = path.join(vscodeDir, "launch.json");
  const template = getLaunchTemplate();
  let updated;
  try {
    const file = await fsp.readFile(launchPath).catch(error => {
      if (error.code !== "ENOENT") throw error;
      return undefined;
    });
    if (vscode.workspace.textDocuments.some(doc => doc.isDirty && path.relative(launchPath, doc.uri.fsPath) === "")) {
      throw new Error("Save your unsaved changes first.");
    }
    if (file) {
      const text = file.toString("utf8");
      if (!Buffer.from(text).equals(file)) throw new Error("Expected UTF-8 text.");
      updated = insertLaunchConfig(text, template);
      if (updated !== undefined) await fsp.writeFile(launchPath, updated, "utf8");
    } else {
      updated = JSON.stringify({ version: "0.2.0", configurations: [template] }, null, 2) + "\n";
      await fsp.mkdir(vscodeDir, { recursive: true });
      await fsp.writeFile(launchPath, updated, { flag: "wx" });
    }
  } catch (error) {
    vscode.window.showErrorMessage("Could not update launch.json: " + error.message);
    return;
  }
  await vscode.window.showTextDocument(vscode.Uri.file(launchPath));
  vscode.window.showInformationMessage(updated === undefined
    ? "Debug NeoCore already exists in launch.json." : "NeoCore launch config was created.");
}

class NeoCoreDebugConfigurationProvider {
  constructor(context) {
    this.context = context;
  }

  resolveDebugConfiguration(folder, config) {
    if (!config.type && !config.request && !config.name) {
      config.type = "neocore";
      config.request = "launch";
      config.name = "Debug NeoCore";
      config.program = "${file}";
      if (folder) config.cwd = "${workspaceFolder}";
    }
    for (const key of launchPaths) {
      if (config[key]) config[key] = resolveVariables(config[key], folder, true);
    }
    return config;
  }

  resolveDebugConfigurationWithSubstitutedVariables(folder, config) {
    for (const key of launchPaths) {
      if (typeof config[key] === "string") config[key] = config[key].replaceAll("\0", "$");
    }
    if (!config.program) {
      vscode.window.showErrorMessage("NeoCore debug launch needs a program path.");
      return undefined;
    }

    const cwd = config.cwd || "";
    const base = folder?.uri.fsPath || (path.isAbsolute(config.program) ? path.dirname(config.program) : "");
    if (!base && !path.isAbsolute(cwd)) {
      vscode.window.showErrorMessage("A relative NeoCore program path needs a workspace folder or an absolute cwd.");
      return undefined;
    }
    config.cwd = path.resolve(base, cwd);
    if (!path.isAbsolute(config.program)) {
      config.program = path.resolve(config.cwd, config.program);
    }

    const extension = path.extname(config.program);
    if ((process.platform === "win32" ? extension.toLowerCase() : extension) !== ".nc") {
      vscode.window.showErrorMessage("NeoCore debugging requires a .nc file.");
      return undefined;
    }

    if (!fs.existsSync(config.program)) {
      vscode.window.showErrorMessage(`NeoCore file not found: ${config.program}`);
      return undefined;
    }

    // launch.json에 빈 문자열을 지정하면 이번 실행에서만 가져오는 파일 옆을 사용한다.
    if (config.libPath === undefined) {
      const library = projectPath(vscode.workspace.getConfiguration("neoCore", folder?.uri), "libPath", folder);
      if (library) config.libPath = library;
    }
    config.adapterPath = config.adapterPath || findAdapterPath(this.context, folder);
    if (!config.adapterPath || !fs.existsSync(config.adapterPath)) {
      vscode.window.showErrorMessage(
        "NeoCore debug adapter was not found. Build the NeoCore console (root NeoCore.sln) or set neoCore.debugAdapterPath."
      );
      return undefined;
    }

    return config;
  }
}

class NeoCoreDebugAdapterDescriptorFactory {
  constructor(context) {
    this.context = context;
  }

  createDebugAdapterDescriptor(session) {
    const folder = session.workspaceFolder;
    const adapterPath = session.configuration.adapterPath || findAdapterPath(this.context, folder);
    const cwd = session.configuration.cwd || folder?.uri.fsPath || path.dirname(adapterPath);
    const args = ["--dap"];
    const config = vscode.workspace.getConfiguration("neoCore", folder?.uri);
    addProjectOptions(args, config, folder);
    return new vscode.DebugAdapterExecutable(adapterPath, args, { cwd });
  }
}

class NeoCoreLanguageClient {
  constructor(executablePath, cwd, args) {
    this.args = args;
    this.executablePath = executablePath;
    this.cwd = cwd;
    this.process = undefined;
    this.buffer = Buffer.alloc(0);
    this.nextRequestId = 1;
    this.pendingRequests = new Map();
    this.incremental = false;
    this.documentEpoch = 0;
  }

  start(onFailure) {
    if (this.process) {
      return true;
    }

    try {
      this.process = spawn(this.executablePath, this.args, {
        cwd: this.cwd,
        stdio: ["pipe", "pipe", "pipe"],
        windowsHide: true
      });
    } catch (error) {
      onFailure(`NeoCore language server failed to start. ${error.message}`);
      return false;
    }

    const child = this.process;
    this.stopping = undefined;
    let initialized = false;
    let failure;
    let stderr = "";
    // 실행 중에는 계속 비우되, 알림에 쓸 마지막 부분만 보관한다.
    child.stderr.setEncoding("utf8");
    child.stderr.on("data", text => { stderr = (stderr + text).slice(-2048); });
    child.stderr.on("error", error => { failure = error.message; });
    child.stdout.on("data", (data) => {
      if (this.process === child) this.onData(data);
    });
    const onPipeError = error => {
      failure ||= error.message;
      this.disconnect(child);
    };
    child.stdin.on("error", onPipeError);
    child.stdout.on("error", onPipeError);
    child.on("exit", () => this.onExit(child));
    child.on("error", error => {
      failure = error.message;
      this.onExit(child);
    });
    // exit나 EPIPE 직후에도 오류 출력이 더 올 수 있다. 모든 파이프가 닫힐 때 한 번만 알린다.
    child.once("close", (code, signal) => {
      const reason = stderr.trim() || failure || (signal ? `Signal ${signal}.` : `Exit code ${code}.`);
      const state = initialized ? "stopped unexpectedly" : "failed to start";
      onFailure(`NeoCore language server ${state}. ${reason}`);
    });
    this.request("initialize", { processId: process.pid, rootUri: null, capabilities: {
      textDocument: {
        hover: { contentFormat: ["markdown", "plaintext"] },
        documentSymbol: { hierarchicalDocumentSymbolSupport: true }
      }
    } }, error => { failure = error.message; })
      .then((result) => {
        if (this.process !== child || this.stopping) return;
        if (!result?.capabilities) {
          failure ||= "No valid initialize response. Check neoCore.languageServerPath.";
          this.disconnect(child);
          return;
        }
        initialized = true;
        this.incremental = result.capabilities.textDocumentSync === 2;
        this.notify("initialized", {});
      });
    return true;
  }

  disconnect(child) {
    if (this.process !== child) return;
    // 초기화 실패나 파이프 단절 시 대기 요청은 즉시 끝내고 서버에는 종료할 시간을 준다.
    child.stdin.destroy();
    this.waitForExit(child);
    this.onExit(child);
  }

  onExit(child) {
    if (this.process !== child) return;
    this.process = undefined;
    for (const resolve of this.pendingRequests.values()) {
      resolve(undefined);
    }
    this.pendingRequests.clear();
  }

  onData(data) {
    this.buffer = Buffer.concat([this.buffer, data]);
    while (true) {
      const headerEnd = this.buffer.indexOf("\r\n\r\n");
      if (headerEnd < 0) {
        return;
      }

      const header = this.buffer.subarray(0, headerEnd).toString("ascii");
      const match = /Content-Length:\s*(\d+)/i.exec(header);
      if (!match) {
        this.buffer = Buffer.alloc(0);
        return;
      }

      const contentLength = Number(match[1]);
      const messageEnd = headerEnd + 4 + contentLength;
      if (this.buffer.length < messageEnd) {
        return;
      }

      const text = this.buffer.subarray(headerEnd + 4, messageEnd).toString("utf8");
      this.buffer = this.buffer.subarray(messageEnd);
      try {
        const message = JSON.parse(text);
        if (message.method === "textDocument/publishDiagnostics") {
          if (this === languageClient) setLspDiagnostics(message.params);
          continue;
        }
        if (message && Object.prototype.hasOwnProperty.call(message, "id")) {
          const resolve = this.pendingRequests.get(message.id);
          if (resolve) {
            this.pendingRequests.delete(message.id);
            resolve(message.result, message.error);
          }
        }
      } catch (_) {
        // 잘못된 서버 출력이 편집기 동작을 막지 않게 한다.
      }
    }
  }

  send(message) {
    const child = this.process;
    if (!child || !child.stdin.writable) return false;

    const body = Buffer.from(JSON.stringify(message), "utf8");
    const header = Buffer.from(`Content-Length: ${body.length}\r\n\r\n`, "ascii");
    const frame = Buffer.concat([header, body]);
    try {
      child.stdin.write(frame);
      return true;
    } catch (_) {
      this.disconnect(child);
      return false;
    }
  }

  notify(method, params) {
    return this.send({ jsonrpc: "2.0", method, params });
  }

  request(method, params, onError) {
    if (!this.process) {
      return Promise.resolve(undefined);
    }

    const id = this.nextRequestId++;
    return new Promise((resolve) => {
      const timeout = setTimeout(() => {
        if (this.pendingRequests.delete(id)) {
          resolve(undefined);
        }
      }, 5000);
      this.pendingRequests.set(id, (result, error) => {
        clearTimeout(timeout);
        if (error) onError?.(error);
        resolve(result);
      });
      if (!this.send({ jsonrpc: "2.0", id, method, params })) {
        this.pendingRequests.delete(id);
        clearTimeout(timeout);
        resolve(undefined);
      }
    });
  }

  openDocument(document) {
    ++this.documentEpoch;
    this.notify("textDocument/didOpen", {
      textDocument: {
        uri: document.uri.toString(),
        languageId: document.languageId,
        version: document.version,
        text: document.getText()
      }
    });
  }

  changeDocument(document, changes) {
    ++this.documentEpoch;
    const incremental = this.incremental && changes?.length && changes.every(change => change.range);
    const contentChanges = incremental
      ? [...changes].sort((a, b) => b.rangeOffset - a.rangeOffset).map(({ range, text }) => ({
          range: {
            start: { line: range.start.line, character: range.start.character },
            end: { line: range.end.line, character: range.end.character }
          }, text
        }))
      : [{ text: document.getText() }];
    this.notify("textDocument/didChange", {
      textDocument: { uri: document.uri.toString(), version: document.version },
      contentChanges
    });
  }

  watchedFile(uri, type) {
    // 열린 파일의 저장 알림은 같은 편집본으로 조회 중인 응답을 무효화하지 않는다.
    const path = uri.toString();
    if (vscode.workspace.textDocuments.some(doc => isNeoCoreDocument(doc) && doc.uri.toString() === path)) return;
    // 변경 전의 모듈 타입으로 계산한 응답은 현재 파일 버전이 같아도 버린다.
    ++this.documentEpoch;
    this.notify("workspace/didChangeWatchedFiles", { changes: [{ uri: path, type }] });
  }

  closeDocument(document) {
    ++this.documentEpoch;
    this.notify("textDocument/didClose", {
      textDocument: { uri: document.uri.toString() }
    });
  }

  async query(method, document, position, context) {
    const version = document.version;
    const epoch = this.documentEpoch;
    const result = await this.request("textDocument/" + method, {
      textDocument: { uri: document.uri.toString(), version },
      position: position && { line: position.line, character: position.character },
      context
    });
    return epoch === this.documentEpoch && document.version === version && !document.isClosed ? result : undefined;
  }

  async completion(document, position, triggerCharacter) {
    const context = triggerCharacter ? { triggerKind: 2, triggerCharacter } : undefined;
    const result = await this.query("completion", document, position, context);
    return result && Array.isArray(result.items) ? result.items : [];
  }

  signatureHelp(document, position) {
    return this.query("signatureHelp", document, position);
  }

  waitForExit(child) {
    if (!this.stopping) {
      this.stopping = new Promise((resolve) => {
        const timer = setTimeout(() => child.kill("SIGKILL"), 2000);
        child.once("close", () => {
          clearTimeout(timer);
          resolve();
        });
      });
    }
    return this.stopping;
  }

  dispose() {
    const child = this.process;
    if (!child || this.stopping) return this.stopping;

    ++this.documentEpoch;
    const stopped = this.waitForExit(child);
    this.request("shutdown", {}).then(() => {
      if (this.process === child && this.notify("exit", {})) {
        child.stdin.end();
      }
    });
    return stopped;
  }
}

function isNeoCoreDocument(document) {
  return document && document.languageId === "neocore";
}

function findLanguageServerPath(context, folder) {
  const configured = vscode.workspace.getConfiguration("neoCore", folder?.uri).get("languageServerPath");
  return configured ? resolveVariables(configured, folder) : findAdapterPath(context, folder);
}

function openNeoCoreSettings() {
  return vscode.commands.executeCommand("workbench.action.openSettings", "neoCore");
}

function releaseLanguageClient() {
  const stopped = languageClient?.dispose();
  languageClient = undefined;
  documentSymbols?.dispose();
  documentSymbols = undefined;
  return stopped;
}

function restartLanguageClient(context) {
  const generation = ++languageServerGeneration;
  releaseLanguageClient();
  lspDiagnostics.clear();
  async function reportFailure(message) {
    // 설정을 바꾸거나 확장을 종료한 뒤에는 이전 서버의 종료와 예전 알림의 선택을 무시한다.
    if (generation !== languageServerGeneration) return;
    releaseLanguageClient();
    lspDiagnostics.clear();
    const action = await vscode.window.showErrorMessage(message, "Open Settings", "Retry");
    if (generation !== languageServerGeneration) return;
    if (action === "Retry") restartLanguageClient(context);
    if (action === "Open Settings") openNeoCoreSettings();
  }

  const folder = vscode.workspace.workspaceFolders?.[0];
  const executablePath = findLanguageServerPath(context, folder);
  if (!executablePath || !fs.existsSync(executablePath)) {
    const location = executablePath ? ` at ${executablePath}` : "";
    reportFailure(`NeoCore language server was not found${location}. Build the console or set neoCore.languageServerPath.`);
    return;
  }

  const cwd = folder ? folder.uri.fsPath : path.dirname(executablePath);
  const config = vscode.workspace.getConfiguration("neoCore", folder?.uri);
  const args = ["--lsp", "--max-errors", String(config.get("maxDiagnostics", 100))];
  addProjectOptions(args, config, folder);
  const library = projectPath(config, "libPath", folder);
  if (library) args.push("--lib-path", library);
  const client = new NeoCoreLanguageClient(executablePath, cwd, args);
  if (!client.start(reportFailure)) return;
  languageClient = client;
  for (const document of vscode.workspace.textDocuments) {
    if (isNeoCoreDocument(document)) client.openDocument(document);
  }

  // VS Code는 문서 버전과 공급자가 같으면 빈 심볼 목록도 재사용한다.
  // 연결마다 공급자를 새로 등록해야 복구 직후 편집 없이도 개요가 갱신된다.
  documentSymbols = vscode.languages.registerDocumentSymbolProvider("neocore", {
    async provideDocumentSymbols(document) {
      const result = await client.query("documentSymbol", document);
      return Array.isArray(result) ? result.map(toDocumentSymbol) : [];
    }
  });
}

function toCompletionItem(item) {
  const completion = new vscode.CompletionItem(item.label, item.kind ? item.kind - 1 : vscode.CompletionItemKind.Text);
  completion.detail = item.detail;
  completion.documentation = item.documentation;
  completion.insertText = item.textEdit?.newText ?? item.insertText ?? item.label;
  if (item.textEdit) completion.range = toRange(item.textEdit.range);
  return completion;
}

function toSignatureHelp(result) {
  if (!result || !Array.isArray(result.signatures) || result.signatures.length === 0) {
    return undefined;
  }

  const help = new vscode.SignatureHelp();
  help.activeSignature = result.activeSignature || 0;
  help.activeParameter = result.activeParameter || 0;
  help.signatures = result.signatures.map((signature) => {
    const information = new vscode.SignatureInformation(signature.label, signature.documentation);
    information.parameters = (signature.parameters || []).map(
      (parameter) => new vscode.ParameterInformation(parameter.label, parameter.documentation)
    );
    return information;
  });
  return help;
}

function setLspDiagnostics(params) {
  if (!lspDiagnostics || !params?.uri) return;
  if (params.version !== undefined) {
    const open = vscode.workspace.textDocuments.find(doc => doc.uri.toString() === params.uri);
    if (open && open.version !== params.version) return;
  }
  const diagnostics = (params.diagnostics || []).map((item) => {
    const start = item.range.start;
    const end = item.range.end;
    const value = new vscode.Diagnostic(new vscode.Range(start.line, start.character, end.line, end.character), item.message, vscode.DiagnosticSeverity.Error);
    value.source = "NeoCore";
    return value;
  });
  lspDiagnostics.set(vscode.Uri.parse(params.uri), diagnostics);
}

function setCompileDiagnostic(body) {
  if (!debugDiagnostics || !body || !body.source || !body.source.path) {
    return;
  }

  const line = Math.max(0, (body.line || 1) - 1);
  const column = Math.max(0, (body.column || 1) - 1);
  const message = body.message || body.raw || "NeoCore compile failed.";
  const uri = vscode.Uri.file(body.source.path);
  const range = new vscode.Range(line, column, line, column + 1);
  const diagnostic = new vscode.Diagnostic(range, message, vscode.DiagnosticSeverity.Error);
  diagnostic.source = "NeoCore Debug";

  debugDiagnostics.set(uri, [diagnostic]);
}

function toRange({ start, end }) {
  return new vscode.Range(start.line, start.character, end.line, end.character);
}

function toDocumentSymbol(item) {
  // LSP의 SymbolKind 번호는 1부터, VS Code의 번호는 0부터 시작한다.
  const symbol = new vscode.DocumentSymbol(item.name, "", item.kind - 1, toRange(item.range), toRange(item.selectionRange));
  if (item.children) symbol.children = item.children.map(toDocumentSymbol);
  return symbol;
}

function activate(context) {
  if (!vscode.workspace.isTrusted) return;
  lspDiagnostics = vscode.languages.createDiagnosticCollection("neocore");
  debugDiagnostics = vscode.languages.createDiagnosticCollection("neocore-debug");
  context.subscriptions.push(lspDiagnostics, debugDiagnostics);

  context.subscriptions.push(
    vscode.debug.registerDebugConfigurationProvider(
      "neocore",
      new NeoCoreDebugConfigurationProvider(context)
    )
  );
  context.subscriptions.push(
    vscode.debug.registerDebugAdapterDescriptorFactory(
      "neocore",
      new NeoCoreDebugAdapterDescriptorFactory(context)
    )
  );
  context.subscriptions.push(
    vscode.languages.registerCompletionItemProvider(
      "neocore",
      {
        async provideCompletionItems(document, position, _token, context) {
          const items = await languageClient?.completion(document, position, context?.triggerCharacter);
          return items ? items.map(toCompletionItem) : [];
        }
      },
      ".", '"', "'"
    )
  );
  context.subscriptions.push(
    vscode.languages.registerSignatureHelpProvider(
      "neocore",
      {
        async provideSignatureHelp(document, position) {
          return toSignatureHelp(await languageClient?.signatureHelp(document, position));
        }
      },
      "(",
      ","
    )
  );
  context.subscriptions.push(
    vscode.languages.registerHoverProvider("neocore", {
      async provideHover(document, position) {
        const result = await languageClient?.query("hover", document, position);
        return result?.contents?.value ? new vscode.Hover(new vscode.MarkdownString(result.contents.value)) : undefined;
      }
    })
  );
  context.subscriptions.push(
    vscode.languages.registerDefinitionProvider("neocore", {
      async provideDefinition(document, position) {
        const result = await languageClient?.query("definition", document, position);
        return result ? new vscode.Location(vscode.Uri.parse(result.uri), toRange(result.range)) : undefined;
      }
    })
  );
  // 작업 폴더 감시는 한 번만 등록하고, 서버가 재시작되면 현재 연결로 알린다.
  const scripts = vscode.workspace.createFileSystemWatcher("**/*.nc");
  context.subscriptions.push(
    scripts,
    scripts.onDidCreate(uri => languageClient?.watchedFile(uri, 1)),
    scripts.onDidChange(uri => languageClient?.watchedFile(uri, 2)),
    scripts.onDidDelete(uri => languageClient?.watchedFile(uri, 3))
  );
  context.subscriptions.push(
    vscode.workspace.onDidOpenTextDocument((document) => {
      if (isNeoCoreDocument(document) && languageClient) {
        languageClient.openDocument(document);
      }
    })
  );
  context.subscriptions.push(
    vscode.workspace.onDidChangeTextDocument((event) => {
      if (isNeoCoreDocument(event.document)) {
        debugDiagnostics.delete(event.document.uri);
        languageClient?.changeDocument(event.document, event.contentChanges);
      }
    })
  );
  context.subscriptions.push(
    vscode.workspace.onDidCloseTextDocument((document) => {
      if (isNeoCoreDocument(document)) {
        debugDiagnostics.delete(document.uri);
        languageClient?.closeDocument(document);
      }
    })
  );
  context.subscriptions.push(
    vscode.commands.registerCommand("neoCore.createLaunchConfig", createLaunchConfig)
  );
  context.subscriptions.push(
    vscode.commands.registerCommand("neoCore.openSettings", openNeoCoreSettings),
    vscode.commands.registerCommand("neoCore.restartLanguageServer", () => restartLanguageClient(context))
  );
  context.subscriptions.push(
    vscode.debug.onDidStartDebugSession((session) => {
      if (session.type === "neocore") {
        debugDiagnostics.clear();
      }
    })
  );
  context.subscriptions.push(
    vscode.debug.onDidReceiveDebugSessionCustomEvent((event) => {
      if (event.session.type !== "neocore") {
        return;
      }
      if (event.event === "neoCoreCompileError") {
        setCompileDiagnostic(event.body);
      }
    })
  );
  function configurationChanged() {
    debugDiagnostics.clear();
    restartLanguageClient(context);
  }
  context.subscriptions.push(
    vscode.workspace.onDidChangeConfiguration((event) => {
      if (event.affectsConfiguration("neoCore")) configurationChanged();
    })
  );
  if (vscode.workspace.onDidChangeWorkspaceFolders) {
    context.subscriptions.push(vscode.workspace.onDidChangeWorkspaceFolders(configurationChanged));
  }
  restartLanguageClient(context);
}

function deactivate() {
  ++languageServerGeneration;
  const stopped = releaseLanguageClient();
  lspDiagnostics?.dispose();
  debugDiagnostics?.dispose();
  return stopped;
}

module.exports = {
  activate,
  deactivate
};

