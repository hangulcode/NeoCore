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
  assert.deepStrictEqual(scopedWords("import readings /* notes */ as library; struct P {int alias;}; p.alias;", controlScope),
    ["import", "as", "struct"]);
  assert.deepStrictEqual(scopedWords("import assets as asset; int assigned;", controlScope), ["import", "as"]);
  assert.deepStrictEqual(scopedWords("if (item is Mover) moved = item as Mover;", "keyword.operator.neocore"),
    ["is", "=", "as"]);
  assert.deepStrictEqual(scopedWords("m.try_get(1, out output);", "storage.modifier.neocore"), ["out"]);
  assert.deepStrictEqual(scopedWords('print("is as out"); // is as out', "keyword.operator.neocore"), []);
  const importHead = grammar.tokenizeLine("import readings /* split */", tm.INITIAL);
  const importTail = grammar.tokenizeLine(" as library; p.alias;", importHead.ruleStack);
  assert.deepStrictEqual(importTail.tokens.filter(token => token.scopes.includes(controlScope)).map(token => token.startIndex), [1]);
  for (const unfinished of ["import", "import math", "import math // unfinished", "import readings as", "import readings as local"]) {
    const broken = grammar.tokenizeLine(unfinished, tm.INITIAL);
    const line = "  int afterBrokenImport = 1;";
    const next = grammar.tokenizeLine(line, broken.ruleStack);
    assert.deepStrictEqual(next.tokens, grammar.tokenizeLine(line, tm.INITIAL).tokens, unfinished);
  }
  function multilineWords(lines, scope) {
    let state = tm.INITIAL;
    const words = [];
    for (const line of lines) {
      const parsed = grammar.tokenizeLine(line, state);
      state = parsed.ruleStack;
      for (const token of parsed.tokens) {
        if (token.scopes.includes(scope)) words.push(line.slice(token.startIndex, token.endIndex));
      }
    }
    return words;
  }
  for (const gap of ["", "// notes", "/* notes */"]) {
    assert.deepStrictEqual(multilineWords(["import readings", gap, "as lib; int alias;"], controlScope), ["import", "as"]);
  }
  for (const gap of [[], [""], ["// split"], ["/* notes", " */"]]) {
    assert.deepStrictEqual(multilineWords(["import", ...gap, " readings as lib; int alias;"], controlScope), ["import", "as"]);
  }
  const typeScope = "storage.type.neocore";
  for (const gap of [["/* gap */"], ["/* gap", "*/"]]) {
    for (const [head, rest] of [["import readings", " as lib;"], ["import", " readings as lib;"]]) {
      const start = [head, ...gap.slice(0, -1)];
      const last = gap[gap.length - 1];
      assert.deepStrictEqual(multilineWords([...start, last + rest], controlScope), ["import", "as"]);
      assert.deepStrictEqual(multilineWords([...start, last + " int next=1;"], typeScope), ["int"]);
    }
  }
  assert.deepStrictEqual(multilineWords(["list /*", " type */", "<Vector3> rows;"], typeScope), ["list", "Vector3"]);
  assert.deepStrictEqual(multilineWords(["fn /*", " type */", "(Quaternion)->int f;"], typeScope), ["fn", "Quaternion", "int"]);
  assert.deepStrictEqual(multilineWords(["enum Kind {", "  set", "}; Kind k=Kind.", "set", ";"], typeScope), []);
  assert.deepStrictEqual(multilineWords(["print(a.", "  Vector3", "); int x;"], typeScope), ["int"]);
  assert.deepStrictEqual(scopedWords('string s="x"..Vector3(1,2,3).x;', typeScope), ["string", "Vector3"]);
  for (const gap of ["", " // next", " /* units */"]) {
    assert.deepStrictEqual(multilineWords(['string s="v"..Vector3' + gap, "(1,2,3).x;"], typeScope), ["string", "Vector3"]);
  }
  for (const type of ["Vector2", "Vector3", "Vector4", "Quaternion"]) {
    for (const prefix of [type + " v=", type + " Get(){return ", type + " v=true?"]) {
      assert.deepStrictEqual(multilineWords([prefix + type, "(1,2,3);"], typeScope), [type, type]);
    }
    assert.deepStrictEqual(multilineWords(['string s="v".. /* gap */ ' + type, "(1,2,3).x;"], typeScope), ["string", type]);
    assert.deepStrictEqual(multilineWords(["print(s. /* gap */", type, ");"], typeScope), []);
    assert.deepStrictEqual(multilineWords(["print(s. /* gap */ " + type, ");"], typeScope), []);
  }
  for (const [line, types] of [
    ["enum Kind { Zero, set, fn, Vector3, JobPool = 4 };", []],
    ["struct S { int set; int fn; int Vector3; };", ["int", "int", "int"]],
    ["Kind.set; s.fn; Kind.Vector3; s.JobPool; s.fn(1);", []],
    ["int coroutine = 1; int JobPool = 2; print(JobPool);", ["int", "int"]],
    ["set<int> ids; coroutine<fn(int)->void> task;", ["set", "int", "coroutine", "fn", "int", "void"]],
    ["JobPool pool; list<JobResult> results; Vector3 v = Vector3(1, 2, 3);", ["JobPool", "list", "JobResult", "Vector3", "Vector3"]],
    ["fn(Vector3, Quaternion)->Vector3 transform;", ["fn", "Vector3", "Quaternion", "Vector3"]],
    ["fn(int JobPool)->Vector3 { return Vector3(0,0,0); }", ["fn", "int", "Vector3", "Vector3"]],
    ["system.jsonDecode /* target */ <Vector3>(data); list< /* type */ JobResult> rows;", ["Vector3", "list", "JobResult"]],
    ["for (int JobPool in 0, 3) print(JobPool);", ["int"]],
    ["map<string, list<Vector3>> points; set /* gap */ <int> ids;", ["map", "string", "list", "Vector3", "set", "int"]]
  ]) assert.deepStrictEqual(scopedWords(line, typeScope), types, line);
  for (const [head, tail, name, types] of [
    ["set", "<int> ids;", "set", ["int"]],
    ["  fn /* type */", "(Vector3, Quaternion)->int f;", "fn", ["Vector3", "Quaternion", "int"]],
    ["Vector3 // unit", "position;", "Vector3", []],
    ["export JobPool", "pool;", "JobPool", []],
    ["void F(coroutine", "<fn(Vector3)->void> task) {}", "coroutine", ["fn", "Vector3", "void"]],
    ["list // points", "  /* unit */ <Vector3> positions;", "list", ["Vector3"]],
    ["map", "<string, list<Quaternion>> rotations;", "map", ["string", "list", "Quaternion"]],
    ["array", "<Vector4> colors;", "array", ["Vector4"]],
    ["fn", "int JobPool = 0;", "fn", ["int"]]
  ]) {
    const first = grammar.tokenizeLine(head, tm.INITIAL);
    assert(first.tokens.some(t => t.scopes.includes(typeScope) && head.slice(t.startIndex, t.endIndex) === name), head);
    const next = grammar.tokenizeLine(tail, first.ruleStack);
    assert.deepStrictEqual(next.tokens.filter(t => t.scopes.includes(typeScope)).map(t => tail.slice(t.startIndex, t.endIndex)), types, tail);
    const after = "int JobPool = 1;";
    assert.deepStrictEqual(grammar.tokenizeLine(after, next.ruleStack).tokens, grammar.tokenizeLine(after, tm.INITIAL).tokens, tail);
  }
  for (const identifier of ["Kind.set", "s.fn", "s.Vector3", "int JobPool"]) {
    assert(!scopedWords(identifier, typeScope).includes(identifier.split(/[ .]/).pop()), identifier);
  }
  const typeHead = grammar.tokenizeLine("map<string,", tm.INITIAL);
  const typeTail = grammar.tokenizeLine("  Vector3> values; int JobPool = 1;", typeHead.ruleStack);
  assert.deepStrictEqual(typeTail.tokens.filter(t => t.scopes.includes(typeScope)).map(t => t.startIndex), [2, 19]);
  const functionScope = "entity.name.function.neocore";
  assert.deepStrictEqual(scopedWords("system.set(values); coroutine.resume(task);", functionScope), ["set", "resume"]);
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
