"""Check reproducible, well-typed game logic against an independent integer model."""

import argparse
from pathlib import Path
from random import Random
import subprocess
import tempfile


def expr(rng, atoms, depth):
    if not depth or rng.randrange(5) == 0:
        return rng.choice(atoms)
    lhs, a = expr(rng, atoms, depth - 1)
    rhs, b = expr(rng, atoms, depth - 1)
    op = rng.choice(["+", "-", "min", "max", "mul"])
    if op == "mul":
        scale = rng.randint(1, 6)
        return f"({lhs} * {scale})", a * scale
    if op in ("min", "max"):
        test, combine = ("<", min) if op == "min" else (">", max)
        return f"({lhs} {test} {rhs} ? {lhs} : {rhs})", combine(a, b)
    return f"({lhs} {op} {rhs})", a + b if op == "+" else a - b


def scenario(seed, index):
    rng = Random((seed << 32) + index)
    a, b, c = [rng.randint(-80, 80) for _ in range(3)]
    code = [f"int Case{index}(int a, int b, int c) {{"]
    atoms = [("a", a), ("b", b), ("c", c)]
    setup, start = expr(rng, atoms, 2)
    code.append(f"int score = {setup};")
    # 각 연산을 독립적으로 계산한 뒤 중간 상태를 다음 연산에서 다시 읽는다.
    score = start
    for i, kind in enumerate(rng.sample(range(8), rng.randint(3, 7))):
        term, n = expr(rng, atoms + [("score", score)], rng.randint(0, 2))
        code.append(f"int v{i} = {term};")
        v = f"v{i}"
        if kind == 0:
            code += [f"list<int> xs = [a, {v}];", "list<int> ys = xs.concat([b, c]);",
                     "xs[1] += 1;", "score += ys[1] + xs[1] + ys[3];"]
            score += 2 * n + 1 + c
        elif kind == 1:
            code += [f'map<string,int> hp = {{"now":{v}}};', 'hp["now"] = hp["now"] + b;',
                     'score -= hp["now"];']
            score -= n + b
        elif kind == 2:
            code += [f"int state = {v};",
                     "fn(int)->int advance = fn(int d)->int {state += d; return state;};",
                     "score += advance(a) - advance(b) + state;"]
            score += n - b
        elif kind == 3:
            code += [f"Stats original = Stats({v}, [b]);", "Stats copy = original;",
                     "copy.points += a;", "copy.items[0] += c;",
                     "score += original.points + copy.points + original.items[0];"]
            score += 2 * n + a + b + c
        elif kind == 4:
            times = rng.randint(1, 7)
            code += [f"array<int> history = array<int>({times}, {v});",
                     f"for (int i in 0,{times}) {{ history[i] += i; score += history[i]; }}"]
            score += times * n + times * (times - 1) // 2
        elif kind == 5:
            code += [f"list<int> data = [{v}, b, c];",
                     "list<int> restored = system.jsonDecode<list<int>>(system.jsonEncode(data));",
                     "score -= restored[0] - restored[2];"]
            score -= n - c
        elif kind == 6:
            method = rng.choice(["intersection", "union", "difference"])
            code += [f"set<int> old = set<int>([a, c, {v}]);", "set<int> fresh = set<int>([b, c]);",
                     f"score += old.{method}(fresh).len() * 11 + old.len();"]
            old = {a, c, n}
            score += len(getattr(old, method)({b, c})) * 11 + len(old)
        else:
            code += [f"list<int> gain = [{v}];", "fn(int)->void action = fn(int x)->void {gain[0] += x; yield; gain[0] += b;};",
                     "coroutine<fn(int)->void> job = coroutine.create(action);",
                     "coroutine.resume(job, a);", "score += gain[0];",
                     "coroutine.resume(job, c);", "score -= gain[0];"]
            score -= b
    code += ["return score;", "}", f"print(Case{index}({a},{b},{c}));"]
    return "\n".join(code), str(score)


def run(binary, path, debug):
    cmd = [str(binary)] + (["--debug"] if debug else []) + ["--file", str(path)]
    result = subprocess.run(cmd, cwd=path.parent, capture_output=True, timeout=60, encoding="utf-8", errors="replace")
    if result.returncode:
        raise RuntimeError(f"{cmd} exit={result.returncode}\n{result.stdout}\n{result.stderr}")
    return result.stdout.splitlines()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("console", type=Path)
    parser.add_argument("--debug-console", type=Path)
    parser.add_argument("--seed", type=int, default=20261219)
    parser.add_argument("--first", type=int, default=0)
    parser.add_argument("--cases", type=int, default=100)
    args = parser.parse_args()
    if args.cases <= 0 or args.first < 0:
        parser.error("expected positive case count and nonnegative first case")
    modes = [(args.console.resolve(), False)]
    if args.debug_console:
        modes.extend([(args.console.resolve(), True), (args.debug_console.resolve(), False),
                      (args.debug_console.resolve(), True)])
    with tempfile.TemporaryDirectory(prefix="neocore-game-") as folder:
        path = Path(folder) / "play.nc"
        end = args.first + args.cases
        for first in range(args.first, end, 25):
            source = ["import system; import coroutine;", "struct Stats { int points; list<int> items; };"]
            expected = []
            for i in range(first, min(end, first + 25)):
                program, value = scenario(args.seed, i)
                source.append(program)
                expected.append(value)
            path.write_text("\n".join(source) + "\n", encoding="utf-8")
            for exe, debug in modes:
                try:
                    actual = run(exe, path, debug)
                    if actual != expected:
                        case = next((i for i, pair in enumerate(zip(actual, expected)) if pair[0] != pair[1]),
                                    min(len(actual), len(expected)))
                        raise RuntimeError(f"case={first + case} expected={expected} got={actual}")
                except (RuntimeError, subprocess.TimeoutExpired) as error:
                    raise SystemExit(f"seed={args.seed} first={first} cases={len(expected)} "
                                     f"console={exe} debug={debug}\n{error}") from error
            if (first - args.first + len(expected)) % 1000 == 0:
                print(f"checked={first - args.first + len(expected)}", flush=True)
    print(f"PASS seed={args.seed} cases={args.cases} modes={len(modes)}")


if __name__ == "__main__":
    main()
