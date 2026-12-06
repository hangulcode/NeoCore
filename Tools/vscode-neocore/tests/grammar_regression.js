const assert = require("assert");
const fs = require("fs");
const path = require("path");
const tm = require("vscode-textmate");
const onig = require("vscode-oniguruma");

async function main() {
  const wasm = fs.readFileSync(require.resolve("vscode-oniguruma/release/onig.wasm"));
  await onig.loadWASM(wasm.buffer.slice(wasm.byteOffset, wasm.byteOffset + wasm.byteLength));
  const grammarPath = path.join(__dirname, "../syntaxes/nc.tmLanguage.json");
  const registry = new tm.Registry({
    onigLib: Promise.resolve({
      createOnigScanner: patterns => new onig.OnigScanner(patterns),
      createOnigString: text => new onig.OnigString(text)
    }),
    loadGrammar: async () => tm.parseRawGrammar(fs.readFileSync(grammarPath, "utf8"), grammarPath)
  });
  const grammar = await registry.loadGrammar("source.neocore");
  for (const quote of ["'", '"']) {
    for (const ending of ["oops", "oops\\"]) {
      const broken = grammar.tokenizeLine("string broken=" + quote + ending, tm.INITIAL);
      const next = grammar.tokenizeLine("int good=7;", broken.ruleStack);
      assert(next.tokens[0].scopes.includes("storage.type.neocore"), JSON.stringify(next.tokens));
    }
  }
}

main().catch(error => { console.error(error); process.exitCode = 1; });
