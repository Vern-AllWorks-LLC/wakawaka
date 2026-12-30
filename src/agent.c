/* agent.c — features for AI agents: built-in docs, a JSON-lines REPL and an MCP server. */
#include "waka.h"

/* ═══════════════════════════ documentation ════════════════════════════ */
static const char DOC_INDEX[] =
"WakaWaka " WAKA_VERSION " reference. Topics (waka doc <topic>):\n"
"  syntax      variables, literals, operators, control flow\n"
"  functions   functions, defaults, keyword args, closures, pipes, decorators, macros\n"
"  types       values, strings, lists, maps, tuples, ranges, casts, `is` tests\n"
"  oop         structs, classes, inheritance, interfaces, enums, operator overloading\n"
"  errors      Option/Result, ?, ??, ?., match, panics and runtime errors\n"
"  concurrency goroutines, channels, actors, async/await, defer\n"
"  modules     imports (.wk files, python, js, c, java, swift)\n"
"  stdlib      every built-in function and module member (generated from this build)\n"
"  ai          the ai module (Claude), tensors, autodiff, ML, data pipelines\n"
"  io          files, shell, http, sql, json/csv/yaml, regex, time, os\n"
"  web         `waka serve` pages and templates\n"
"  cli         commands, --json output, sandboxing and limits, exit codes\n"
"  agents      using waka from an AI agent (MCP server, JSONL REPL, tips)\n"
"  all         everything above\n";

static const char DOC_SYNTAX[] =
"SYNTAX\n"
"  let x = 1;            immutable binding (reassignment is an error)\n"
"  var n = 0;            mutable binding\n"
"  const PI2 = 6.28;     constant\n"
"  let a: int = 1;       optional type annotations: int float str bool list map any ?T []T (A, B)\n"
"  let q, r = divmod(17, 5);   destructuring (also: let (a, b) = pair;  a, b = b, a)\n"
"  // line comment   /* block comment */      semicolons are optional at line ends\n"
"\n"
"  Literals: 42 0xff 0b1010 1_000 3.14 1e-3 true false none \"text\\n\" r\"raw\" [1, 2] {\"k\": v} (1, \"a\")\n"
"  f-strings: f\"{name} is {age:>3} years, pi={pi:.2f}, hex={n:x}, {x=}, {s!r}\"\n"
"            (Python format spec: [[fill]align][sign][#][0][width][,][.prec][type], types d b o x X e f g %)\n"
"  Operators: + - * / % **  == != < > <= >=  && || ! (and or not)  & | ^ ~ << >>\n"
"             x in coll   x not in coll   x is int   a ?? b   a?.b   a?.[i]   v |> f   a..b  a..=b\n"
"  Integer / integer floors (7 / 2 == 3, -7 / 2 == -4); use floats for true division.\n"
"  Integers are 64-bit; overflow is a runtime error rather than silently wrapping.\n"
"  + concatenates strings (non-strings are converted), lists and maps; \"ab\" * 3 repeats.\n"
"\n"
"CONTROL FLOW\n"
"  if c { } else if d { } else { }        if is also an expression: let s = if c { \"a\" } else { \"b\" };\n"
"  while c { }     do { } while c;        for (var i = 0; i < n; i += 1) { }\n"
"  for x in list { }   for i in 0..10 { }   for k, v in map { }   for (a, b) in pairs { }\n"
"  break / continue, with labels:  outer: for i in 0..5 { for j in 0..5 { break outer; } }\n"
"  let label = match v { 0 => \"zero\", 1 | 2 => \"few\", 3..=9 => \"some\", n if n < 0 => \"neg\", _ => \"many\" };\n"
"  Blocks and match arms evaluate to their last expression.\n";

static const char DOC_FUNCTIONS[] =
"FUNCTIONS\n"
"  fn greet(name: str, greeting: str = \"Hello\") -> str { return f\"{greeting}, {name}!\"; }\n"
"  greet(\"Bob\", greeting: \"Hi\")      keyword arguments by parameter name\n"
"  fn sum_all(..nums) { return sum(nums); }      variadic parameter (also nums..)\n"
"  fn divmod2(a, b) { return a / b, a % b; }     multiple returns become a tuple\n"
"  fn twice(x) => x * 2;                         expression body\n"
"  A function body's last expression is its value when there is no return.\n"
"  Functions are hoisted: top-level fns can be called before their definition.\n"
"  Calling with too many/too few arguments or an unknown keyword is a runtime error.\n"
"\n"
"CLOSURES AND PIPES\n"
"  let add = |a, b| a + b;   let noargs = || 42;   let blk = |x| { let y = x * 2; y + 1 };\n"
"  let anon = fn(x: int) -> int { return x * 3; };\n"
"  [1, 2, 3, 4] |> filter(|n| n % 2 == 0) |> map(|n| n * n) |> sum    (left value becomes the first argument)\n"
"  spread: f(..args)   [..a, ..b]\n"
"\n"
"DECORATORS AND MACROS\n"
"  @memoize fn fib(n) { ... }       caches results by argument values\n"
"  @deprecated fn old() { ... }     warns once on stderr\n"
"  macro square(x) { x * x }        compile-time expansion at call sites\n"
"  comptime { 2 * 3.14 }            evaluated once\n";

static const char DOC_TYPES[] =
"VALUES AND TYPES\n"
"  none bool int float str list map tuple range fn class/struct instances some/ok/err chan tensor\n"
"  typeof(x) -> \"int\" | \"float\" | \"str\" | \"[]\" (list) | \"map\" | ...;  type(x) -> \"list\" etc.\n"
"  x is int   x is str   x is Point   x is ?int   x is not none\n"
"  Casts: x as int, x as float, x as str, x as bool, \"0x1f\" as int; int(s)/float(s) return none on failure.\n"
"  Truthiness: none, false, 0, 0.0, \"\", [], {}, err(...) are false; everything else is true.\n"
"  Equality is structural for lists, maps, tuples, some/ok/err, structs and enum variants; identity for class instances\n"
"  unless the class defines fn operator==.\n"
"\n"
"STRINGS (UTF-8; length and indexing count characters)\n"
"  s.len() upper() lower() trim() trimStart() trimEnd() split(sep?) lines() chars() bytes() encode()\n"
"  startsWith(p) endsWith(p) contains(sub) indexOf(sub) lastIndexOf(sub) count(sub) replace(a, b)\n"
"  slice(a, b) substring(a, b) s[i] s[a:b] s[-1] repeat(n) padStart(w, c) padEnd(w, c) center(w)\n"
"  capitalize() title() reverse() isDigit() isAlpha() isSpace() join(list) format(...) toInt() toFloat()\n"
"  parseInt() / parseFloat() return ok(v) or err(msg)\n"
"LISTS (mutable)\n"
"  push(x) pop() pop(i) shift() unshift(x) insert(i, x) remove(x) removeAt(i) extend(l) clear()\n"
"  sort(key: f, reverse: true) sorted() sortBy(f) reverse() reversed() map(f) filter(f) reject(f)\n"
"  reduce(f, init) forEach(f) any(f) all(f) find(f) findIndex(f) count(x|f) sum() min() max() avg()\n"
"  first() last() get(i, default) slice(a, b) take(n) skip(n) chunk(n) flat() flatMap(f) zip(l)\n"
"  enumerate() unique() groupBy(f) join(sep) contains(x) indexOf(x) isEmpty() len() copy()\n"
"  Indexing: l[0], l[-1], l[1:3], l[::2]; out-of-range index is a runtime error (use get or ?.[ ]).\n"
"MAPS (insertion ordered; keys: str int float bool tuple none)\n"
"  m[\"k\"] (none if missing)  m.k (key access when no method has that name)  m[\"k\"] = v\n"
"  get(k, default) set(k, v) has(k) delete(k) keys() values() entries() len() isEmpty() merge(m2)\n"
"  update(m2) forEach(|k, v| ..) filter(|k, v| ..) mapValues(f) setDefault(k, v) copy()\n"
"RANGES: 0..5 (exclusive) 1..=5 (inclusive) range(a, b, step); r.contains(x) r.len() r.step(n)\n"
"OPTION/RESULT methods: isSome isNone isOk isErr unwrap expect(msg) unwrapOr(d) unwrapOrElse(f) map(f)\n"
"  mapErr(f) andThen(f) orElse(f) ok() err() .value\n"
"NUMBERS: abs() round(n) floor() ceil() sqrt() toFixed(n) clamp(lo, hi) pow(e) times(f)\n";

static const char DOC_OOP[] =
"STRUCTS\n"
"  struct Point { x: float, y: float = 0.0 }\n"
"  impl Point { fn dist(self, o: Point) -> float { return math.sqrt((self.x-o.x)**2 + (self.y-o.y)**2); } }\n"
"  let p = Point { x: 1.0, y: 2.0 };  let q = Point { x: 3.0 };  let r = Point { ..p, x: 9.0 };\n"
"  Point(1.0, 2.0) also works when there is no constructor (positional fields, or keywords).\n"
"CLASSES\n"
"  class Shape { var color: str; fn new(color: str) { self.color = color; } fn area(self) -> float { return 0.0; } }\n"
"  class Circle extends Shape {\n"
"      var r: float;\n"
"      fn new(r: float, color: str) -> Circle { return Circle { r: r, color: color }; }\n"
"      override fn area(self) -> float { return math.PI * self.r * self.r; }\n"
"      fn describe(self) -> str { return f\"{super.area()} -> {self.area():.2f}\"; }\n"
"      fn operator+(self, o: Circle) -> Circle { return Circle.new(self.r + o.r, self.color); }\n"
"      fn toString(self) -> str { return f\"Circle({self.r})\"; }   // used by println / str()\n"
"  }\n"
"  Circle.new(2.0, \"red\") calls fn new (it may return an instance or fill self).\n"
"  abstract class / abstract fn; interface Drawable { fn draw(self); } and impl Drawable for Circle { ... }\n"
"  Overloadable: operator+ - * / % ** == != < > <= >= operator[] operator[]= operator()\n"
"ENUMS\n"
"  enum Color { Red, Green, Blue }            Color.Red or Red; match c { Red => .., _ => .. }\n"
"  enum Shape { Circle(float), Rect(float, float) }\n"
"  let s = Shape.Rect(2.0, 3.0);  match s { Circle(r) => 3.14 * r * r, Rect(w, h) => w * h }\n"
"  Variants print as Rect(2.0, 3.0); .value holds the payload; enums may have methods (fn in the body or impl).\n";

static const char DOC_ERRORS[] =
"OPTION AND RESULT\n"
"  fn find(xs, t) -> ?int { for i in 0..xs.len() { if xs[i] == t { return some(i); } } return none; }\n"
"  fn parse(s: str) -> Result<int, str> { let n = int(s); if n is none { return err(f\"bad: {s}\"); } return ok(n); }\n"
"  let v = parse(\"42\")?;        ? returns err/none early from the enclosing function, unwraps ok/some\n"
"  let name = user?.name ?? \"anonymous\";      ?. and ?.[ ] short-circuit on none; ?? supplies a default\n"
"  match r { ok(v) => ..., err(e) => ..., }     some(x) / none / ok(x) / err(e) patterns\n"
"PANICS AND RUNTIME ERRORS\n"
"  panic(\"msg\"), assert(cond, \"msg\"), assertEq(a, b), exit(code), x.unwrap() on none/err, division by zero\n"
"  Runtime errors stop the program and report kind, message, file:line:col, source line and call stack.\n"
"  Error kinds: runtime type name index value io permission limit syntax ffi panic.\n"
"  With --json the error is returned as an object (see waka doc cli).\n";

static const char DOC_CONCURRENCY[] =
"CONCURRENCY\n"
"  go worker(1, ch);            run a call on a new thread (arguments are evaluated first)\n"
"  go { ...block... }           run a block concurrently\n"
"  let ch = chan(10);  ch <- v;  ch.send(v);  let x = recv(ch);  let y = <-ch;  ch.recv(timeout: 1.0)\n"
"  ch.tryRecv() -> some(v)/none   ch.close()   for msg in ch { } (until closed)   chan(0) is unbounded\n"
"  The interpreter uses a global lock: goroutines interleave, blocking calls (sleep, recv, shell, http,\n"
"  sql) let others run. Use channels to collect results.\n"
"ACTORS\n"
"  actor Counter { var n: int; fn new(start: int) { self.n = start; } fn run(self) { while true { receive { x => self.n += x } } } }\n"
"  let c = spawn Counter.new(0);  c.send(5);     spawn starts fn run on its own thread with a mailbox\n"
"  receive timeout 0.5 { pattern => body }        (default timeout 0.1s; no message = no-op)\n"
"ASYNC\n"
"  async fn fetch(u) { ... }   let r = await fetch(u);   (async functions run synchronously when awaited)\n"
"DEFER\n"
"  defer println(\"closed\");  runs when the enclosing function returns (LIFO), even on errors.\n";

static const char DOC_MODULES[] =
"IMPORTS\n"
"  import \"util.wk\" as u;        a WakaWaka file (path relative to the importing file, then cwd, then WAKA_PATH)\n"
"  import util;                    util.wk next to the file, or a built-in module alias\n"
"  module geometry { fn area(r) { ... } }    inline namespace: geometry.area(2)\n"
"FOREIGN CODE\n"
"  import python \"numpy\" as np;   uses the python3 on PATH (or WAKA_PYTHON / WAKA_LIBPYTHON); values convert\n"
"                                   both ways; Python objects keep methods, operators, indexing and iteration\n"
"  pyblock { import statistics\n            result = statistics.mean(nums) }   runs Python with your variables; new names come back\n"
"  import js \"lodash\" as _;        Node.js bridge (needs node on PATH)\n"
"  import c \"libm\" as m;  m.cos(0.5)   numeric C functions (up to 6 double args) or string/int args\n"
"  import java \"java.lang.Math\" as JM;  JM.max(3, 7)     (needs a JDK)\n"
"  import swift \"Foundation\" as F;                        (needs swift)\n"
"  py.available() py.eval(\"1+1\") jvm.available() node.available() node.eval(\"1+2\")\n"
"  FFI is denied under --sandbox unless --allow-ffi.\n";

static const char DOC_AI[] =
"AI MODULE (Claude Messages API; needs network access)\n"
"  Credentials: ANTHROPIC_API_KEY, or ANTHROPIC_AUTH_TOKEN, or a browser sign-in via `ant auth login`.\n"
"  let r = ai.complete(\"Summarise: ...\", system: \"Be brief\", effort: \"low\", max_tokens: 2000);\n"
"  r.text  r.stop_reason  r.usage  r.content  r.refused   (default model: claude-opus-5-5; model: \"...\" overrides)\n"
"  ai.chat([{\"role\": \"user\", \"content\": \"hi\"}], system: \"...\")\n"
"  ai.json(\"Extract name and age\", schema: {\"type\": \"object\", \"properties\": {...}, \"required\": [...], \"additionalProperties\": false})\n"
"  Agent loop with WakaWaka functions as tools (schemas come from parameter annotations):\n"
"    fn weather(city: str) -> str { return f\"Sunny in {city}\"; }\n"
"    let r = ai.agent(\"What's the weather in Paris?\", tools: [weather], max_turns: 10);\n"
"    r.text  r.steps (tool, input, output, error)  r.messages\n"
"    tools may also be {\"name\": .., \"description\": .., \"fn\": f, \"params\": <JSON schema>} maps.\n"
"  Several tool calls in one turn run concurrently on separate threads; parallel: false runs them in order.\n"
"  Full example: examples/news_agent.wk (a web-browsing agent with search_web and fetch_page tools).\n"
"  Refusals are reported with r.refused == true; server-side fallbacks are on by default (fallback: false disables).\n"
"  Other providers (OpenAI-compatible APIs), same functions and response shape:\n"
"    ai.complete(\"hi\", provider: \"xai\")  provider: anthropic | openai | xai | deepseek | moonshot | glm | openrouter | openai-compatible\n"
"    ai.configure(provider: \"deepseek\", model: \"deepseek-v4-pro\", api_key: k, base_url: u)   or WAKA_AI_PROVIDER\n"
"    keys: XAI_API_KEY DEEPSEEK_API_KEY MOONSHOT_API_KEY ZAI_API_KEY OPENROUTER_API_KEY OPENAI_API_KEY; ai.providers() lists defaults\n"
"TENSORS\n"
"  tensor.from([[1, 2], [3, 4]]) zeros([2, 3]) ones(3) eye(3) arange(0, 5) linspace(0, 1, 5) rand([2, 2]) randn(3)\n"
"  t + u, t * 2.0 (broadcasting), t.matmul(u) dot sum mean std min max argmax shape() reshape([3, 2])\n"
"  transpose() flatten() abs sqrt exp log relu sigmoid softmax tanh clip(lo, hi) map(f) toList(nested: true) t[i]\n"
"AUTODIFF:  ad.grad(|x| x * x, 3.0) == 6.0   ad.dual(v, d)  ad.sin/cos/exp/log/sqrt/tanh/sigmoid/pow  ad.gradient(f, [x, y])\n"
"PIPELINES: pipeline.from(xs).filter(f).map(f).batch(32).shuffle().take(n).skip(n).zip(ys).collect() / .count() / .reduce(f)\n"
"ML (pure C, no dependencies)\n"
"  let s = ml.trainTestSplit(X, y, test_size: 0.2, seed: 42);   // [Xtrain, Xtest, ytrain, ytest]\n"
"  ml.LinearRegression().fit(X, y)  .predict(X) .r2Score(X, y) .coef() .intercept()   ml.Ridge(alpha: 1.0)\n"
"  ml.LogisticRegression(lr: 0.5, iters: 500)  .fit .predict .proba .score\n"
"  ml.KMeans(3).fit(X) .labels() .centers() .predict(X) .inertia()   ml.accuracy(p, y)  ml.mse(p, y)\n"
"STATS: stats.mean median mode stdev variance pstdev percentile range normalize minmax zscore correlation\n"
"       covariance linearRegression(xs, ys)\n"
"MODELS: model.save(weights_map, \"m.wktm\") model.load(path) model.setMeta(m, k, v) model.meta(m, k) model.loadGGUF(path)\n"
"DATAFRAME: DataFrame.readCSV(path) .from({col: [...]}) df.head(n) .filter(col, \">\", v) .sortBy(col, false)\n"
"           .groupBy(col).mean() .select(cols) .describe() .columns() .shape() .toList() df[\"col\"] df.col\n"
"PLOT: plot.line(x: xs, y: ys, label: \"..\") scatter bar hist(data, bins: 20) title xlabel ylabel save(\"chart.svg\")\n"
"GPU: gpu.available() gpu.devices() gpu.run(kernel_source) (OpenCL, loaded at runtime when present)\n";

static const char DOC_IO[] =
"FILES:  file.read(p) write(p, s) append(p, s) lines(p) exists(p) isFile isDir size mtime remove rename copy\n"
"        mkdir(p) ls(dir) walk(dir) glob(\"**/*.wk\") join(a, b) basename dirname ext abspath\n"
"        let f = file.open(p, \"w\"); f.write(s); f.close();   for line in file.open(p) { }\n"
"SHELL:  let out = $`ls -la {dir}`;   interpolated values are shell-quoted (lists expand to quoted words)\n"
"        shell.run(\"make test\", timeout: 60) -> {code, stdout, stderr, ok, timedOut}; shell.status() shell.stderr()\n"
"HTTP:   let r = http.get(url, headers: {...}); r.status r.ok r.text() r.json() r.headers\n"
"        http.post(url, {\"a\": 1})  (maps/lists are sent as JSON)  put patch delete request(method, url, ...)\n"
"        https uses libcurl when installed, otherwise the curl command.\n"
"SQL:    let db = sql.connect(\"sqlite:app.db\");  (or \":memory:\"; needs the sqlite3 shared library)\n"
"        db.exec(@sql`INSERT INTO t VALUES ({a}, {b})`)   interpolations become bound parameters\n"
"        for row in db.query(@sql`SELECT * FROM t WHERE x > {min}`) { println(row.name); }\n"
"        db.one(q)  db.lastInsertId()  db.transaction(|tx| { tx.exec(...); })  db.query(\"SELECT ?\", [1])\n"
"JSON:   json.parse(s) json.tryParse(s) -> ok/err  json.stringify(v, indent: 2)  json.load(p)  json.dump(p, v)\n"
"CSV:    csv.parse(text) (rows as maps)  csv.parseRows  csv.load(p)  csv.stringify(rows)  csv.dump(p, rows)\n"
"YAML:   yaml.parse(s) yaml.parseAll(s) yaml.load(p) yaml.stringify(v) yaml.dump(p, v)\n"
"REGEX:  regex.test(pat, s) match search fullmatch groups findAll matches replace(pat, repl|fn, s) split escape\n"
"        let re = regex.compile(r\"(\\w+)@(\\w+)\", flags: \"i\"); re.findAll(s)   (Python re syntax)\n"
"CRYPTO: crypto.sha256(s) md5 sha1 sha512 hmac(key, msg) randomHex(n) uuid() base64Encode/base64Decode\n"
"TIME:   time.now() ms() monotonic() sleep(s) format(ts, \"%Y-%m-%d\") parse(s, fmt) iso() today()\n"
"OS:     os.env(\"HOME\", default) getenv setenv args() cwd() chdir platform() (linux, darwin, win32, android, ios) arch() cpuCount() pid() exit(n)\n"
"I/O:    println(a, b, sep: \", \", end: \"\\n\") print eprintln readln(prompt) readlines() readAll()\n"
"RAND:   rand.int(lo, hi) float(lo, hi) bool() choice(l) shuffle(l) sample(l, k) seed(n) normal(mu, sigma) uuid()\n"
"MATH:   math.PI E TAU INF NAN sqrt pow abs floor ceil round(x, n) log(x, base) log2 log10 sin cos tan ...\n"
"        gcd lcm factorial isNan isInf isClose clamp lerp sign hypot degrees radians\n";

static const char DOC_WEB[] =
"WEB SERVER:  waka serve [dir] --port 8080 --host 127.0.0.1\n"
"  Static files are served by extension whitelist; .wk files run as pages; directories use index.wk/index.html.\n"
"  Templates mix HTML with  <?= expr ?>  and  <?wk code ?>  (control flow may span literal HTML).\n"
"  Page globals: request {method, path, GET, POST, query, headers, body, cookies, remote_addr},\n"
"  _GET _POST _COOKIE _SERVER, echo(x), header(name, value), status(code), die(msg), escape(s), sendJSON(v).\n"
"  println in a page writes to the response. pyblock is disabled in pages. Errors produce a 500 page.\n";

static const char DOC_CLI[] =
"COMMANDS\n"
"  waka run app.wk [args]   waka run - < app.wk   waka app.wk   waka eval 'println(1 + 2)'\n"
"  waka check app.wk [--json]   waka fmt app.wk [--check|--stdout|--json]   waka build app.wk -o app\n"
"  waka repl [--jsonl]   waka serve [dir]   waka mcp   waka doc [topic] [--json]   waka version [--json]\n"
"MACHINE-READABLE OUTPUT\n"
"  waka run --json app.wk  prints exactly one JSON object:\n"
"    {\"ok\", \"exit_code\", \"stdout\", \"stderr\", \"error\": null | {kind, message, file, line, col, source, stack:[{fn, file, line}]},\n"
"     \"duration_ms\", \"truncated\"}   (eval adds \"value\": repr of the final expression)\n"
"  waka check --json  -> {files: [{file, diagnostics: [{severity, code, message, file, line, col, hint}]}], errors, warnings, ok}\n"
"  waka fmt --json --stdout -> {files: [{file, ok, changed, formatted}]}\n"
"SANDBOX AND LIMITS\n"
"  --sandbox denies shell, network, FFI and environment access and limits files to the current and temp\n"
"  directories. Re-enable selectively: --allow-shell --allow-net --allow-ffi --allow-env --allow-read[=PATH]\n"
"  --allow-write[=PATH] --allow-all. Limits: --timeout S  --max-memory MB  --max-output BYTES  --max-steps N.\n"
"  --seed N makes rand.* deterministic. --cwd DIR runs from another directory. NO_COLOR=1 disables colour.\n"
"EXIT CODES\n"
"  0 success   1 runtime error or panic   2 syntax error / usage / missing file   3 check found errors\n"
"  124 time limit   N exit(N) from the program\n"
"BUILD\n"
"  waka build app.wk -o app embeds the program and the .wk files it imports into a copy of the waka\n"
"  executable: no compiler needed, runs anywhere the waka binary runs. Arguments go to the program.\n";

static const char DOC_AGENTS[] =
"USING WAKA FROM AN AI AGENT\n"
"  MCP: add a stdio server with command `waka` and args [\"mcp\"]. Tools:\n"
"    waka_run      {code | file, args?, stdin?, timeout?=30, sandbox?=true, allow?=[shell, net, ffi, env, read, write], cwd?}\n"
"    waka_eval     {code, session?=\"default\", timeout?}   persistent interpreter state between calls\n"
"    waka_reset    {session?}\n"
"    waka_check    {code | file}       static diagnostics (types, undefined names, arity, immutability)\n"
"    waka_format   {code | file}       formatted source (comments preserved)\n"
"    waka_docs     {topic?}            this reference\n"
"  Results are JSON with stdout, stderr, exit code and structured errors (file, line, col, stack).\n"
"  JSONL REPL: `waka repl --jsonl` reads one request per line: {\"id\": 1, \"code\": \"...\", \"timeout\": 10}\n"
"    or raw code, and writes {\"id\", \"ok\", \"value\", \"stdout\", \"stderr\", \"error\", \"duration_ms\"} per line.\n"
"  CLI: prefer `waka run --json --sandbox --timeout 30 file.wk` and `waka check --json` in loops.\n"
"TIPS FOR WRITING WAKAWAKA\n"
"  - Use var for anything you reassign; let bindings are immutable.\n"
"  - int / int floors; write 7.0 / 2 for 3.5.\n"
"  - Strings print without quotes inside lists: println([\"a\"]) shows [a]; use repr(x) or {x!r} for quotes.\n"
"  - m[\"missing\"] is none; list[out_of_range] is an error: use l.get(i) or l?.[i].\n"
"  - int(\"x\") / float(\"x\") return none; s.toInt() raises; s.parseInt() returns ok/err.\n"
"  - Prefer Result-returning functions with ? over panics for recoverable errors.\n"
"  - Run `waka check` before `waka run` to catch undefined names and arity mistakes cheaply.\n";

static char *docs_stdlib_text;

static void stdlib_listing(SB *sb) {
    Interp *I = interp_new("<doc>", NULL, NULL);
    Env *b = I->builtins;
    int i;
    SB fns;
    sb_init(&fns);
    sb_puts(sb, "STANDARD LIBRARY (generated from this build)\n\nGlobal functions:\n  ");
    {
        int col = 2;
        for (i = 0; i < b->n; i++) {
            if (b->slots[i].v.t != T_BUILTIN) continue;
            if (col + (int)b->slots[i].name->len > 100) { sb_puts(sb, "\n  "); col = 2; }
            sb_puts(sb, b->slots[i].name->name);
            sb_puts(sb, " ");
            col += (int)b->slots[i].name->len + 1;
        }
    }
    sb_puts(sb, "\n\nModules:\n");
    for (i = 0; i < b->n; i++) {
        Module *m;
        int k, col;
        if (b->slots[i].v.t != T_MODULE) continue;
        m = AS_MODULE(b->slots[i].v);
        if (strcmp(m->name->name, b->slots[i].name->name)) continue;   /* alias like re */
        sb_printf(sb, "  %s:", m->name->name);
        col = 4 + (int)m->name->len;
        for (k = 0; k < m->env->n; k++) {
            Slot *s = &m->env->slots[k];
            if (col + (int)s->name->len > 100) { sb_puts(sb, "\n     "); col = 5; }
            sb_printf(sb, " %s", s->name->name);
            col += (int)s->name->len + 1;
        }
        sb_putc(sb, '\n');
    }
    sb_free(&fns);
}

const char *docs_topic(const char *topic) {
    static char *all;
    if (!strcmp(topic, "index") || !strcmp(topic, "help")) return DOC_INDEX;
    if (!strcmp(topic, "syntax")) return DOC_SYNTAX;
    if (!strcmp(topic, "functions")) return DOC_FUNCTIONS;
    if (!strcmp(topic, "types")) return DOC_TYPES;
    if (!strcmp(topic, "oop") || !strcmp(topic, "classes")) return DOC_OOP;
    if (!strcmp(topic, "errors")) return DOC_ERRORS;
    if (!strcmp(topic, "concurrency")) return DOC_CONCURRENCY;
    if (!strcmp(topic, "modules") || !strcmp(topic, "interop")) return DOC_MODULES;
    if (!strcmp(topic, "ai") || !strcmp(topic, "ml")) return DOC_AI;
    if (!strcmp(topic, "io")) return DOC_IO;
    if (!strcmp(topic, "web")) return DOC_WEB;
    if (!strcmp(topic, "cli")) return DOC_CLI;
    if (!strcmp(topic, "agents") || !strcmp(topic, "agent")) return DOC_AGENTS;
    if (!strcmp(topic, "stdlib")) {
        if (!docs_stdlib_text) { SB sb; sb_init(&sb); stdlib_listing(&sb); docs_stdlib_text = sb_take(&sb); }
        return docs_stdlib_text;
    }
    if (!strcmp(topic, "all")) {
        if (!all) {
            SB sb;
            sb_init(&sb);
            sb_puts(&sb, DOC_SYNTAX); sb_putc(&sb, '\n'); sb_puts(&sb, DOC_FUNCTIONS); sb_putc(&sb, '\n');
            sb_puts(&sb, DOC_TYPES); sb_putc(&sb, '\n'); sb_puts(&sb, DOC_OOP); sb_putc(&sb, '\n');
            sb_puts(&sb, DOC_ERRORS); sb_putc(&sb, '\n'); sb_puts(&sb, DOC_CONCURRENCY); sb_putc(&sb, '\n');
            sb_puts(&sb, DOC_MODULES); sb_putc(&sb, '\n'); sb_puts(&sb, DOC_AI); sb_putc(&sb, '\n');
            sb_puts(&sb, DOC_IO); sb_putc(&sb, '\n'); sb_puts(&sb, DOC_WEB); sb_putc(&sb, '\n');
            sb_puts(&sb, DOC_CLI); sb_putc(&sb, '\n'); sb_puts(&sb, DOC_AGENTS); sb_putc(&sb, '\n');
            sb_puts(&sb, docs_topic("stdlib"));
            all = sb_take(&sb);
        }
        return all;
    }
    return NULL;
}
void docs_list(SB *sb) { sb_puts(sb, DOC_INDEX); }

/* ═══════════════════════════ JSONL REPL ═══════════════════════════════ */
static void write_line(SB *sb) { sb_putc(sb, '\n'); fwrite(sb->buf, 1, sb->len, stdout); fflush(stdout); }

int agent_repl_jsonl(Policy *pol) {
    Interp *I;
    Ctx *T, *J;
    char *line = NULL;
    size_t cap = 0;
    WThread *th = thread_current();
    if (pol->sandbox) {
        /* same defaults as `waka run --sandbox` */
        if (!pol->nread && !pol->allow_read) { pol->read_paths = (char **)malloc(sizeof(char *)); pol->read_paths[0] = plat_getcwd(); pol->nread = 1; }
        if (!pol->nwrite && !pol->allow_write) { pol->write_paths = (char **)malloc(sizeof(char *) * 2); pol->write_paths[0] = plat_getcwd(); pol->write_paths[1] = plat_temp_dir(); pol->nwrite = 2; }
        pol->allow_read = pol->allow_write = 1;
    }
    if (pol->max_memory) gc_set_limit(pol->max_memory);
    I = interp_new("<session>", NULL, pol);
    T = ctx_new(I, th);
    J = ctx_new(interp_new("<jsonl>", NULL, NULL), th);
    for (;;) {
        size_t len = 0;
        int c;
        Value req = v_none(), id = v_none(), code, last;
        SB out, err, resp;
        Diag d;
        Program *p;
        int has_value = 0;
        double t0, tmo;
        BLOCKING_BEGIN(T);
        while ((c = fgetc(stdin)) != EOF && c != '\n') {
            if (len + 2 > cap) { cap = cap ? cap * 2 : 4096; line = (char *)realloc(line, cap); }
            line[len++] = (char)c;
        }
        BLOCKING_END(T);
        if (c == EOF && len == 0) break;
        if (!line) { line = (char *)malloc(1); }
        line[len] = 0;
        if (len && line[len - 1] == '\r') line[--len] = 0;
        if (!len) continue;
        if (line[0] == '{') {
            J->sig = SIG_NONE;
            req = json_parse(J, line, len);
            if (J->sig || req.t != T_MAP) {
                sb_init(&resp);
                sb_puts(&resp, "{\"ok\":false,\"error\":{\"kind\":\"protocol\",\"message\":\"invalid JSON request\"}}");
                write_line(&resp);
                sb_free(&resp);
                J->sig = SIG_NONE;
                continue;
            }
            id = map_get_c(req, "id");
            code = map_get_c(req, "code");
            if (truthy(map_get_c(req, "reset"))) {
                I = interp_new("<session>", NULL, pol);
                T = ctx_new(I, th);
                if (code.t != T_STR) {
                    sb_init(&resp);
                    sb_puts(&resp, "{\"id\":");
                    json_write(J, id, &resp, -1, 0, 0);
                    sb_puts(&resp, ",\"ok\":true,\"reset\":true}");
                    write_line(&resp);
                    sb_free(&resp);
                    continue;
                }
            }
        } else code = str_new(line, len);
        if (code.t != T_STR) code = str_c("");
        tmo = num_f(map_get_c(req.t == T_MAP ? req : map_new(), "timeout"));
        if (tmo <= 0) tmo = pol->timeout;
        pol->deadline = tmo > 0 ? plat_monotonic() + tmo : 0;
        sb_init(&out); sb_init(&err);
        I->out.f = NULL; I->out.buf = &out; I->out.written = 0; I->out.truncated = 0; I->out.limit = pol->max_output;
        I->err.f = NULL; I->err.buf = &err; I->err.written = 0; I->err.truncated = 0; I->err.limit = pol->max_output;
        t0 = plat_monotonic();
        T->sig = SIG_NONE;
        p = parse_program(AS_STR(code)->data, (size_t)AS_STR(code)->len, "<session>", 0, &d);
        sb_init(&resp);
        sb_puts(&resp, "{\"id\":");
        json_write(J, id, &resp, -1, 0, 0);
        if (!p) {
            sb_puts(&resp, ",\"ok\":false,\"value\":null,\"stdout\":\"\",\"stderr\":\"\",\"error\":{\"kind\":\"syntax\",\"message\":");
            json_escape(&resp, d.message ? d.message : "syntax error", (size_t)-1);
            sb_printf(&resp, ",\"file\":\"<session>\",\"line\":%d,\"col\":%d,\"stack\":[]}}", d.line, d.col);
        } else {
            interp_expand_macros(I, p);
            last = interp_eval_repl(T, p, &has_value);
            sb_printf(&resp, ",\"ok\":%s,\"value\":", T->sig == SIG_NONE ? "true" : "false");
            if (!T->sig && has_value) { SB r; sb_init(&r); value_repr(T, last, &r); json_escape(&resp, r.buf ? r.buf : "", r.len); sb_free(&r); }
            else sb_puts(&resp, "null");
            sb_puts(&resp, ",\"stdout\":");
            json_escape(&resp, out.buf ? out.buf : "", out.len);
            sb_puts(&resp, ",\"stderr\":");
            json_escape(&resp, err.buf ? err.buf : "", err.len);
            sb_puts(&resp, ",\"error\":");
            if (T->sig == SIG_ERROR || T->sig == SIG_PANIC) { char *e = interp_error_json(T); sb_puts(&resp, e); free(e); }
            else if (T->sig == SIG_EXIT) sb_printf(&resp, "{\"kind\":\"exit\",\"message\":\"exit(%lld)\",\"file\":\"\",\"line\":0,\"col\":0,\"stack\":[]}", (long long)T->sigval.u.i);
            else sb_puts(&resp, "null");
            sb_printf(&resp, ",\"duration_ms\":%.1f}", (plat_monotonic() - t0) * 1000.0);
        }
        write_line(&resp);
        sb_free(&resp); sb_free(&out); sb_free(&err);
        T->sig = SIG_NONE;
    }
    free(line);
    return 0;
}

/* ═══════════════════════════ MCP server ═══════════════════════════════ */
typedef struct Session { char *name; plat_child *child; } Session;
static Session sessions[32];
static int nsessions;
static Ctx *MJ;   /* JSON helper context */

static Value jget(Value m, const char *k) { return m.t == T_MAP ? map_get_c(m, k) : v_none(); }

static char *self_exe(void) {
    char *e = plat_exe_path();
    return e ? e : wk_strdup("waka");
}

static char *tmp_source(const char *code, size_t len) {
    char *t = plat_temp_dir();
    unsigned int r;
    SB p;
    plat_random_bytes(&r, sizeof r);
    sb_init(&p);
    sb_printf(&p, "%s%cwaka-mcp-%08x.wk", t, PLAT_SEP, r);
    free(t);
    plat_write_file(p.buf, code, len, 0);
    return sb_take(&p);
}

/* argv builder */
typedef struct Argv { const char **v; int n, cap; char **owned; int nown; } Argv;
static void av_push(Argv *a, const char *s) {
    if (a->n + 2 > a->cap) { a->cap = a->cap ? a->cap * 2 : 16; a->v = (const char **)realloc(a->v, sizeof(char *) * (size_t)a->cap); }
    a->v[a->n++] = s;
    a->v[a->n] = NULL;
}
static void av_own(Argv *a, char *s) {
    a->owned = (char **)realloc(a->owned, sizeof(char *) * (size_t)(a->nown + 1));
    a->owned[a->nown++] = s;
    av_push(a, s);
}
static void av_free(Argv *a) { int i; for (i = 0; i < a->nown; i++) free(a->owned[i]); free(a->owned); free(a->v); }

static void add_policy_args(Argv *av, Value args) {
    Value sb = jget(args, "sandbox"), allow = jget(args, "allow"), cwd = jget(args, "cwd");
    double tmo = num_f(jget(args, "timeout"));
    char buf[64];
    if (sb.t == T_NONE || truthy(sb)) av_push(av, "--sandbox");
    if (allow.t == T_LIST) {
        int64_t i;
        for (i = 0; i < AS_LIST(allow)->len; i++) {
            Value x = AS_LIST(allow)->items[i];
            if (x.t == T_STR) {
                const char *s = AS_STR(x)->data;
                SB f;
                if (strcmp(s, "shell") && strcmp(s, "net") && strcmp(s, "ffi") && strcmp(s, "env") && strcmp(s, "read") && strcmp(s, "write") && strcmp(s, "all")
                    && strncmp(s, "read=", 5) && strncmp(s, "write=", 6)) continue;
                sb_init(&f);
                sb_printf(&f, "--allow-%s", s);
                av_own(av, sb_take(&f));
            }
        }
    }
    snprintf(buf, sizeof buf, "%g", tmo > 0 ? tmo : 30.0);
    av_push(av, "--timeout");
    av_own(av, wk_strdup(buf));
    av_push(av, "--max-output");
    av_push(av, "1000000");
    if (cwd.t == T_STR) { av_push(av, "--cwd"); av_own(av, wk_strdup(AS_STR(cwd)->data)); }
}

static Value tool_text(const char *text, size_t n, int is_error) {
    Value r = map_new(), content = list_new(1), c = map_new();
    map_set_c(c, "type", str_c("text"));
    map_set_c(c, "text", str_new(text, n));
    list_push(content, c);
    map_set_c(r, "content", content);
    if (is_error) map_set_c(r, "isError", v_bool(1));
    return r;
}

static Value run_child(Argv *av, const char *input, size_t inlen, double timeout, int *status) {
    plat_proc_result r;
    Value out;
    BLOCKING_BEGIN(MJ);
    plat_run(av->v, NULL, input, inlen, timeout + 10, 4000000, 0, &r);
    BLOCKING_END(MJ);
    *status = r.status;
    if (r.outlen == 0 && r.errlen) out = str_new(r.err, r.errlen);
    else out = str_new(r.out, r.outlen);
    plat_proc_result_free(&r);
    return out;
}

static Value code_or_file(Value args, char **tmp, const char **file) {
    Value code = jget(args, "code"), f = jget(args, "file");
    *tmp = NULL;
    if (code.t == T_STR) { *tmp = tmp_source(AS_STR(code)->data, (size_t)AS_STR(code)->len); *file = *tmp; return v_bool(1); }
    if (f.t == T_STR) { *file = AS_STR(f)->data; return v_bool(1); }
    return v_bool(0);
}

static Value tool_run(Value args) {
    Argv av;
    char *exe = self_exe(), *tmp;
    const char *file;
    Value stdin_v = jget(args, "stdin"), pargs = jget(args, "args"), out;
    int status;
    double tmo = num_f(jget(args, "timeout"));
    memset(&av, 0, sizeof av);
    if (!truthy(code_or_file(args, &tmp, &file))) return tool_text("waka_run needs `code` or `file`", 31, 1);
    av_own(&av, exe);
    av_push(&av, "run");
    av_push(&av, "--json");
    add_policy_args(&av, args);
    av_push(&av, file);
    if (pargs.t == T_LIST) {
        int64_t i;
        for (i = 0; i < AS_LIST(pargs)->len; i++) av_own(&av, wk_strdup(AS_STR(to_str(MJ, AS_LIST(pargs)->items[i]))->data));
    }
    out = run_child(&av, stdin_v.t == T_STR ? AS_STR(stdin_v)->data : NULL, stdin_v.t == T_STR ? (size_t)AS_STR(stdin_v)->len : 0, tmo > 0 ? tmo : 30, &status);
    if (tmp) { plat_remove(tmp); free(tmp); }
    av_free(&av);
    return tool_text(AS_STR(out)->data, (size_t)AS_STR(out)->len, status != 0);
}

static Value tool_check(Value args) {
    Argv av;
    char *exe = self_exe(), *tmp;
    const char *file;
    Value out;
    int status;
    memset(&av, 0, sizeof av);
    if (!truthy(code_or_file(args, &tmp, &file))) return tool_text("waka_check needs `code` or `file`", 33, 1);
    av_own(&av, exe);
    av_push(&av, "check");
    av_push(&av, "--json");
    av_push(&av, file);
    out = run_child(&av, NULL, 0, 60, &status);
    if (tmp) { plat_remove(tmp); free(tmp); }
    av_free(&av);
    return tool_text(AS_STR(out)->data, (size_t)AS_STR(out)->len, 0);
}

static Value tool_format(Value args) {
    Value code = jget(args, "code"), f = jget(args, "file");
    SB out;
    Diag d;
    char *src;
    size_t len;
    const char *name = "<code>";
    if (code.t == T_STR) { src = wk_strndup(AS_STR(code)->data, (size_t)AS_STR(code)->len); len = (size_t)AS_STR(code)->len; }
    else if (f.t == T_STR) {
        name = AS_STR(f)->data;
        src = plat_read_file(name, &len);
        if (!src) return tool_text("file not found", 14, 1);
    } else return tool_text("waka_format needs `code` or `file`", 34, 1);
    sb_init(&out);
    if (fmt_source(src, len, name, &out, &d) < 0) {
        SB e;
        Value r;
        sb_init(&e);
        sb_printf(&e, "%s:%d:%d: syntax error: %s", name, d.line, d.col, d.message ? d.message : "");
        r = tool_text(e.buf, e.len, 1);
        sb_free(&e);
        free(src);
        return r;
    }
    free(src);
    if (truthy(jget(args, "write")) && f.t == T_STR) {
        if (plat_write_file(name, out.buf, out.len, 0) < 0) { sb_free(&out); return tool_text("cannot write file", 17, 1); }
    }
    {
        Value r = tool_text(out.buf ? out.buf : "", out.len, 0);
        sb_free(&out);
        return r;
    }
}

static Session *get_session(Value args, int create) {
    Value s = jget(args, "session");
    const char *name = s.t == T_STR ? AS_STR(s)->data : "default";
    int i;
    for (i = 0; i < nsessions; i++) if (!strcmp(sessions[i].name, name)) {
        if (sessions[i].child && !plat_child_alive(sessions[i].child)) { plat_child_free(sessions[i].child); sessions[i].child = NULL; }
        if (!sessions[i].child && create) break;
        return &sessions[i];
    }
    if (!create) return NULL;
    if (i == nsessions) {
        if (nsessions == 32) { plat_child_free(sessions[0].child); free(sessions[0].name); memmove(sessions, sessions + 1, sizeof(Session) * 31); nsessions--; }
        i = nsessions++;
        sessions[i].name = wk_strdup(name);
    }
    {
        Argv av;
        char *exe = self_exe();
        memset(&av, 0, sizeof av);
        av_own(&av, exe);
        av_push(&av, "repl");
        av_push(&av, "--jsonl");
        add_policy_args(&av, args);
        sessions[i].child = plat_child_spawn(av.v, 0);
        av_free(&av);
    }
    return sessions[i].child ? &sessions[i] : NULL;
}

static Value tool_eval(Value args) {
    Session *s = get_session(args, 1);
    Value code = jget(args, "code"), req;
    SB line;
    char *resp;
    size_t len;
    double tmo = num_f(jget(args, "timeout"));
    if (code.t != T_STR) return tool_text("waka_eval needs `code`", 22, 1);
    if (!s) return tool_text("could not start a session", 25, 1);
    req = map_new();
    map_set_c(req, "code", code);
    if (tmo > 0) map_set_c(req, "timeout", v_float(tmo));
    sb_init(&line);
    json_write(MJ, req, &line, -1, 0, 0);
    sb_putc(&line, '\n');
    plat_child_write(s->child, line.buf, line.len);
    sb_free(&line);
    BLOCKING_BEGIN(MJ);
    resp = plat_child_readline(s->child, (tmo > 0 ? tmo : 30) + 15, &len);
    BLOCKING_END(MJ);
    if (!resp) {
        plat_child_free(s->child);
        s->child = NULL;
        return tool_text("{\"ok\":false,\"error\":{\"kind\":\"limit\",\"message\":\"session did not respond in time and was restarted (state lost)\"}}", 110, 1);
    }
    {
        Value r = tool_text(resp, len, strstr(resp, "\"ok\":false") != NULL);
        free(resp);
        return r;
    }
}

static Value tool_reset(Value args) {
    Session *s = get_session(args, 0);
    if (s && s->child) { plat_child_free(s->child); s->child = NULL; }
    return tool_text("{\"ok\":true,\"reset\":true}", 24, 0);
}

static Value tool_docs(Value args) {
    Value t = jget(args, "topic");
    const char *txt = docs_topic(t.t == T_STR ? AS_STR(t)->data : "index");
    if (!txt) { SB sb; Value r; sb_init(&sb); sb_puts(&sb, "unknown topic. "); docs_list(&sb); r = tool_text(sb.buf, sb.len, 1); sb_free(&sb); return r; }
    return tool_text(txt, strlen(txt), 0);
}

static const char TOOLS_JSON[] =
"[{\"name\":\"waka_run\",\"description\":\"Run a WakaWaka program (source in `code`, or a `file` path) in a fresh sandboxed process and return JSON: {ok, exit_code, stdout, stderr, error:{kind,message,file,line,col,source,stack}, duration_ms}. The sandbox is on by default: shell, network, FFI and env access are denied and files are limited to the working and temp directories; grant capabilities with `allow`. Call waka_docs first if you are unsure of the syntax.\","
"\"inputSchema\":{\"type\":\"object\",\"properties\":{"
"\"code\":{\"type\":\"string\",\"description\":\"WakaWaka source code\"},"
"\"file\":{\"type\":\"string\",\"description\":\"Path to a .wk file (instead of code)\"},"
"\"args\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"Program arguments (os.args())\"},"
"\"stdin\":{\"type\":\"string\",\"description\":\"Text fed to the program's standard input\"},"
"\"timeout\":{\"type\":\"number\",\"description\":\"Seconds before the run is stopped (default 30)\"},"
"\"sandbox\":{\"type\":\"boolean\",\"description\":\"Restrict capabilities (default true)\"},"
"\"allow\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"Capabilities to grant: shell, net, ffi, env, read, write, read=PATH, write=PATH, all\"},"
"\"cwd\":{\"type\":\"string\",\"description\":\"Working directory for the run\"}}}},"
"{\"name\":\"waka_eval\",\"description\":\"Evaluate WakaWaka code in a persistent session (variables, functions and classes survive between calls). Returns JSON {ok, value (repr of the final expression), stdout, stderr, error}. Use different `session` names for independent states.\","
"\"inputSchema\":{\"type\":\"object\",\"properties\":{\"code\":{\"type\":\"string\"},\"session\":{\"type\":\"string\",\"description\":\"Session name (default \\\"default\\\")\"},"
"\"timeout\":{\"type\":\"number\",\"description\":\"Seconds for this evaluation (default 30)\"},\"sandbox\":{\"type\":\"boolean\",\"description\":\"Applies when the session starts (default true)\"},"
"\"allow\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"Capabilities granted when the session starts\"}},\"required\":[\"code\"]}},"
"{\"name\":\"waka_reset\",\"description\":\"Discard a waka_eval session's state.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"session\":{\"type\":\"string\"}}}},"
"{\"name\":\"waka_check\",\"description\":\"Statically check WakaWaka code without running it: syntax errors, undefined names, wrong argument counts, reassigned immutable bindings, type mismatches against annotations, unused variables. Returns JSON diagnostics with line and column.\","
"\"inputSchema\":{\"type\":\"object\",\"properties\":{\"code\":{\"type\":\"string\"},\"file\":{\"type\":\"string\"}}}},"
"{\"name\":\"waka_format\",\"description\":\"Format WakaWaka source (comments preserved). Returns the formatted code; with file and write:true rewrites the file.\","
"\"inputSchema\":{\"type\":\"object\",\"properties\":{\"code\":{\"type\":\"string\"},\"file\":{\"type\":\"string\"},\"write\":{\"type\":\"boolean\"}}}},"
"{\"name\":\"waka_docs\",\"description\":\"WakaWaka language and standard library reference. Topics: index, syntax, functions, types, oop, errors, concurrency, modules, stdlib, ai, io, web, cli, agents, all.\","
"\"inputSchema\":{\"type\":\"object\",\"properties\":{\"topic\":{\"type\":\"string\"}}}}]";

static void mcp_reply(Value id, Value result, int code, const char *message) {
    SB sb;
    sb_init(&sb);
    sb_puts(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    json_write(MJ, id, &sb, -1, 0, 0);
    if (message) {
        sb_printf(&sb, ",\"error\":{\"code\":%d,\"message\":", code);
        json_escape(&sb, message, (size_t)-1);
        sb_puts(&sb, "}}");
    } else {
        sb_puts(&sb, ",\"result\":");
        json_write(MJ, result, &sb, -1, 0, 0);
        sb_putc(&sb, '}');
    }
    sb_putc(&sb, '\n');
    fwrite(sb.buf, 1, sb.len, stdout);
    fflush(stdout);
    sb_free(&sb);
}

int agent_mcp_main(int argc, char **argv) {
    char *line = NULL;
    size_t cap = 0;
    Value tools;
    (void)argc; (void)argv;
    gc_add_root(&MJ, sizeof MJ);
    MJ = ctx_new(interp_new("<mcp>", NULL, NULL), thread_current());
    tools = json_parse(MJ, TOOLS_JSON, strlen(TOOLS_JSON));
    if (MJ->sig) { fprintf(stderr, "waka mcp: internal tool schema error: %s\n", cstr(MJ->errmsg)); return 1; }
    for (;;) {
        size_t len = 0;
        int c;
        Value msg, id, method, params;
        BLOCKING_BEGIN(MJ);
        while ((c = fgetc(stdin)) != EOF && c != '\n') {
            if (len + 2 > cap) { cap = cap ? cap * 2 : 8192; line = (char *)realloc(line, cap); }
            line[len++] = (char)c;
        }
        BLOCKING_END(MJ);
        if (c == EOF && len == 0) break;
        if (!len) continue;
        line[len] = 0;
        MJ->sig = SIG_NONE;
        msg = json_parse(MJ, line, len);
        if (MJ->sig || msg.t != T_MAP) { MJ->sig = SIG_NONE; mcp_reply(v_none(), v_none(), -32700, "parse error"); continue; }
        id = map_get_c(msg, "id");
        method = map_get_c(msg, "method");
        params = map_get_c(msg, "params");
        if (method.t != T_STR) continue;   /* a response to us; ignore */
        {
            const char *m = AS_STR(method)->data;
            int has_id = 0;
            Value tmp;
            has_id = map_get(NULL, msg, str_c("id"), &tmp);
            if (!strcmp(m, "initialize")) {
                Value r = map_new(), caps = map_new(), info = map_new(), pv = jget(params, "protocolVersion");
                map_set_c(r, "protocolVersion", pv.t == T_STR ? pv : str_c("2025-06-18"));
                map_set_c(caps, "tools", map_new());
                map_set_c(r, "capabilities", caps);
                map_set_c(info, "name", str_c("wakawaka"));
                map_set_c(info, "version", str_c(WAKA_VERSION));
                map_set_c(r, "serverInfo", info);
                map_set_c(r, "instructions", str_c("Tools to run, evaluate, check and format WakaWaka (.wk) code. Code runs sandboxed by default; call waka_docs (topic \"agents\" or \"all\") to learn the language."));
                mcp_reply(id, r, 0, NULL);
            } else if (!strncmp(m, "notifications/", 14)) {
                /* no response */
            } else if (!strcmp(m, "ping")) {
                mcp_reply(id, map_new(), 0, NULL);
            } else if (!strcmp(m, "tools/list")) {
                Value r = map_new();
                map_set_c(r, "tools", tools);
                mcp_reply(id, r, 0, NULL);
            } else if (!strcmp(m, "tools/call")) {
                Value name = jget(params, "name"), args = jget(params, "arguments"), r;
                const char *n = name.t == T_STR ? AS_STR(name)->data : "";
                if (args.t != T_MAP) args = map_new();
                if (!strcmp(n, "waka_run")) r = tool_run(args);
                else if (!strcmp(n, "waka_eval")) r = tool_eval(args);
                else if (!strcmp(n, "waka_reset")) r = tool_reset(args);
                else if (!strcmp(n, "waka_check")) r = tool_check(args);
                else if (!strcmp(n, "waka_format")) r = tool_format(args);
                else if (!strcmp(n, "waka_docs")) r = tool_docs(args);
                else { mcp_reply(id, v_none(), -32602, "unknown tool"); continue; }
                mcp_reply(id, r, 0, NULL);
            } else if (!strcmp(m, "resources/list")) {
                Value r = map_new(); map_set_c(r, "resources", list_new(0)); mcp_reply(id, r, 0, NULL);
            } else if (!strcmp(m, "prompts/list")) {
                Value r = map_new(); map_set_c(r, "prompts", list_new(0)); mcp_reply(id, r, 0, NULL);
            } else if (has_id) {
                mcp_reply(id, v_none(), -32601, "method not found");
            }
        }
    }
    {
        int i;
        for (i = 0; i < nsessions; i++) if (sessions[i].child) plat_child_free(sessions[i].child);
    }
    free(line);
    return 0;
}
