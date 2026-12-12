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
  function scopedWords(line, scope) {
    return grammar.tokenizeLine(line, tm.INITIAL).tokens
      .filter(token => token.scopes.includes(scope))
      .map(token => line.slice(token.startIndex, token.endIndex));
  }
  const controlScope = "keyword.control.neocore";
  assert.deepStrictEqual(scopedWords("public enum Mode { Idle, Moving = 3 };", controlScope), ["enum"]);
  assert.deepStrictEqual(scopedWords("import readings /* notes */ as library; struct P {int as;}; p.as;", controlScope),
    ["import", "as", "struct"]);
  assert.deepStrictEqual(scopedWords("import as as as; int as;", controlScope), ["import", "as"]);
  const importHead = grammar.tokenizeLine("import readings /* split */", tm.INITIAL);
  const importTail = grammar.tokenizeLine(" as library; p.as;", importHead.ruleStack);
  assert.deepStrictEqual(importTail.tokens.filter(token => token.scopes.includes(controlScope)).map(token => token.startIndex), [1]);
  const functionScope = "entity.name.function.neocore";
  for (const method of ["jsonDecode", "jsonDecodeOr", "jsonDecodeLenient", "jsonDecodeLenientOr"]) {
    assert.deepStrictEqual(scopedWords("system." + method + " /* type */ <map<string,list<int>>>(data)", functionScope), [method]);
  }
  assert.deepStrictEqual(scopedWords("Calculate /* call */ (x); left < right; obj.field;", functionScope), ["Calculate"]);
  const numbers = ["1.e-2", ".5", "1.", ".25E+1", "3e+18", "10", "0x1F"];
  assert.deepStrictEqual(scopedWords(numbers.join(" + "), "constant.numeric.neocore"), numbers);
  assert.deepStrictEqual(scopedWords("1..2; s2; h.abc3;", "constant.numeric.neocore"), ["1", "2"]);
  for (const quote of ["'", '"']) {
    const escapes = ["\\u0041", "\\uD83D", "\\uDE42", "\\u03a9", "\\n", "\\\\"];
    assert.deepStrictEqual(scopedWords(quote + escapes.join("") + quote, "constant.character.escape.neocore"), escapes);
    for (const ending of ["oops", "oops\\"]) {
      const broken = grammar.tokenizeLine("string broken=" + quote + ending, tm.INITIAL);
      const next = grammar.tokenizeLine("int good=7;", broken.ruleStack);
      assert(next.tokens[0].scopes.includes("storage.type.neocore"), JSON.stringify(next.tokens));
    }
  }
}

main().catch(error => { console.error(error); process.exitCode = 1; });
