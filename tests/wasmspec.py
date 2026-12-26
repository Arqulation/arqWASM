#!/usr/bin/env python3
# Runs the engine on the WebAssembly specification's tests:
#
#   tests/wasmspec.py WAST2JSON TESTSUITE WASMSPEC WORK [name ...]
#
# WAST2JSON is WABT's tool, TESTSUITE a checkout of github.com/WebAssembly/testsuite, WASMSPEC the program
# built from tests/wasmspec.c, WORK a folder for the converted tests. What the engine has no use for
# (vectors, garbage collection, exceptions, 64-bit memories) is left out, and what is skipped is counted.
import json, re, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

LEFT_OUT = re.compile(r'^(simd|relaxed|i8x16|i16x8|i32x4|.*64\.wast$|memory64|array|struct|gc|i31|ref_(cast|test|eq|as)|br_on|extern\.|type-|'
	r'binary-gc|throw|try|tag|return_call|call_ref|cast)')

# (not --enable-all, which writes imports in a form still being proposed)
FEATURES = ['--enable-function-references']


def value(v):
	kind = {'i32': 'i', 'i64': 'l', 'f32': 'f', 'f64': 'd', 'funcref': 'F', 'externref': 'E'}.get(v['type'])
	x = v.get('value')
	if kind is None or isinstance(x, list):
		return None
	if kind == 'F' and x != 'null':
		x = None   # (any function)
	return kind + {'nan:canonical': 'c', 'nan:arithmetic': 'a', 'null': 'n', None: '?'}.get(x, x)


def lines(data):
	for c in data['commands']:
		kind, line = c['type'], c['line']
		name = (c.get('name') or '-').encode().hex() if c.get('name') else '-'
		if kind == 'module':
			yield f"module {line} {name} {c['filename']}"
		elif kind in ('assert_invalid', 'assert_malformed', 'assert_unlinkable', 'assert_uninstantiable'):
			if c.get('module_type', 'binary') == 'binary':
				yield f"{'refuse' if kind != 'assert_uninstantiable' else 'halt'} {line} - {c['filename']}"
		elif kind in ('assert_return', 'assert_trap', 'assert_exhaustion', 'action'):
			a = c['action']
			module = a['module'].encode().hex() if a.get('module') else '-'
			args = [value(v) for v in a.get('args', [])]
			expected = [value(v) for v in c.get('expected', [])] if kind == 'assert_return' else []
			if None in args or None in expected:
				yield f'skip {line} - -'
				continue
			text = c.get('text', '').replace(' ', '_') if kind in ('assert_trap', 'assert_exhaustion') else '-'
			field = a['field'].encode('utf-8', 'surrogatepass').hex() or '-'
			yield ' '.join([a['type'] if kind != 'action' else 'do', str(line), module, field, text, str(len(args)), *args, str(len(expected)), *expected])


def run(wast):
	out = work / wast.stem
	out.mkdir(parents=True, exist_ok=True)
	made = subprocess.run([wast2json, *FEATURES, str(wast), '-o', str(out / 'test.json')], capture_output=True, text=True)
	if made.returncode:
		return wast.name, None, made.stderr.strip().splitlines()[0][-150:] if made.stderr else '?'
	(out / 'test.txt').write_text('\n'.join(lines(json.loads((out / 'test.json').read_text()))) + '\n')
	r = subprocess.run([runner, str(out / 'test.txt')], capture_output=True, text=True, timeout=120)
	return wast.name, r.returncode, r.stdout


wast2json, suite, runner, work = sys.argv[1], Path(sys.argv[2]), sys.argv[3], Path(sys.argv[4])
wanted = sys.argv[5:]
tests = sorted(p for p in suite.glob('*.wast') if (p.stem in wanted if wanted else not LEFT_OUT.match(p.name)))
passed = failed = skipped = 0
bad = []
with ThreadPoolExecutor(4) as pool:
	for name, code, out in pool.map(run, tests):
		if code is None:
			if len(bad) < 8:
				print(f'{name}: not converted: {out}')
			bad.append(name)
			continue
		m = re.search(r'passed (\d+) failed (\d+) skipped (\d+)', out)
		if not m:
			print(f'{name}: CRASHED ({code})\n{out[-300:]}')
			bad.append(name)
			failed += 1
			continue
		p, f, s = map(int, m.groups())
		passed, failed, skipped = passed + p, failed + f, skipped + s
		if f or s:
			print(f'{name}: {p} passed, {f} failed, {s} skipped')
			print('\n'.join(['   ' + x for x in out.splitlines() if not x.startswith('passed')][:6 if not wanted else 1000]))
print(f'{len(tests)} files: {passed} passed, {failed} failed, {skipped} skipped, {len(bad)} files not run')
sys.exit(bool(failed))
