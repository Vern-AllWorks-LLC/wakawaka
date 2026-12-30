# WakaWaka

WakaWaka (`.wk`) is a modern, multi-paradigm, AI-native programming language from [vernallworks.com](https://vernallworks.com) (Vern AllWorks LLC) that fuses Rust-style safety, Go-style concurrency, Python-style expressiveness, and Zig-style compile-time evaluation. Two things set it apart: **it is a safe place to run code an AI agent wrote** (a built-in capability sandbox with resource limits, no containers needed), and **it turns a script into one self-contained executable** of about a megabyte that needs no runtime, packages or installer. The toolchain is a single dependency-free executable written in portable C99 (Linux, macOS, Windows and Android). It runs programs with `waka run`, packages them as standalone native executables with `waka build`, and ships batteries-included: a comment-preserving formatter, a type checker, a REPL, a web server, and first-class tensors, autodiff, ML models, pipelines and model I/O. It is built to be driven by AI agents as well as people: machine-readable `--json` results, a capability sandbox with resource limits, a JSON-lines REPL, an MCP server (`waka mcp`) and built-in reference docs (`waka doc`). Safety is the default — Option/Result types eliminate null crashes, while shell and SQL literals auto-escape interpolated values to prevent injection.

## Why WakaWaka

### A sandbox for code an AI agent wrote

Agents increasingly write code and then run it. In most languages that means trusting the code or building a container around it. WakaWaka has the guard rails built in: `--sandbox` starts with no shell, no network, no foreign-function interop, no environment variables and file access only to the working and temp directories, and you grant each capability by name. Every run can be bounded in time, memory, output and steps, and the result comes back as JSON that says exactly what happened.

```
$ waka run --sandbox --json --timeout 5 --max-memory 256 agent_wrote_this.wk
{"ok":false,"exit_code":1,"error":{"kind":"permission","message":"net access is denied by the sandbox (https://api.example.com); re-run with --allow-net to permit it", ...}, ...}

$ waka run --sandbox --allow-net --allow-read=./data --timeout 30 report.wk   # grant only what it needs
```

The MCP server (`waka mcp`) and the JSON-lines REPL use the same sandbox by default, so an assistant such as Claude Code can be given a WakaWaka tool that runs whatever it writes without touching the rest of the machine.

**Use case:** Let an agent write and run data-wrangling, scraping or calculation code on a developer's laptop or a shared server, with a guarantee it cannot run shell commands, read your SSH keys or phone home unless you allowed it.

### One file to ship: self-contained tools

`waka build` turns a program, and every `.wk` file it imports, into a single native executable. The result is about 1 MB, starts instantly and runs on any machine with the same OS and architecture: no interpreter, virtualenv, `node_modules`, DLLs or installer.

```
$ waka build news_agent.wk -o news
$ scp news server:/usr/local/bin/      # that's the whole deployment
$ ./news anthropic
```

The `waka` toolchain itself is the same kind of file: one ~1–2 MB download per platform for Linux, macOS, Windows and Android, with nothing to install. The interpreter is also available as a library to embed in iOS, Android and desktop apps (see [Embedding in apps](#embedding-in-apps-ios-android-desktop)), with the same sandbox.

**Use case:** Hand a colleague, a customer or a CI job a small command-line tool (an LLM-powered helper, a report generator, a deploy script) as one file they can run, instead of instructions for setting up Python and its packages.

## Language Basics & Syntax

### Variables & Constants

Declare immutable bindings with `let`, mutable ones with `var`, and compile-time constants with `const`. Types are inferred but can be annotated explicitly anywhere.

```
let name = "Wakawaka";           // immutable, inferred as str
var count = 0;                   // mutable int
const VERSION = "1.0.0";         // compile-time constant
let x: int = 42;                 // explicit annotation
let maybe: ?str = none;          // optional type
```

**Use case:** Lock down values that should never change while keeping mutable counters and accumulators clearly marked.

### F-String Interpolation & Format Specifiers

F-strings embed arbitrary expressions inside `{}` and support format specifiers for precision, hex, binary, and octal output.

```
let pi = 3.14159;
println(f"x={x}, y={y:.2f}, flag={flag}");
println(f"{pi:.2f}");    // "3.14"
println(f"{255:x}");     // "ff"
println(f"{10:b}");      // "1010"
```

**Use case:** Build readable, formatted log lines and reports without manual string concatenation.

### Collections: Arrays, Maps & Tuples

Dynamic arrays, string-keyed maps, and fixed tuples are built in, with rich methods and Python-style slice syntax.

```
var nums = [1, 2, 3, 4, 5];
nums.push(6);
let scores = {"Alice": 95, "Bob": 87};
for name in scores.keys() {
    println(f"  {name}: {scores.get(name)}");
}
nums[1:4];      // [2, 3, 4]  (slice)
```

**Use case:** Hold tabular lookups (maps), ordered data (arrays), and grouped return values (tuples) without external libraries.

### Control Flow

WakaWaka offers `if/else`, `while`, `do-while`, range and C-style `for` loops, plus labeled `break` for escaping nested loops.

```
for n in 1..=5 { print(f"{n} "); }
for (let i = 0; i < 5; i += 1) { print(f"{i} "); }
outer:
for i in 0..5 {
    for j in 0..5 {
        if i + j >= 6 { break outer; }
    }
}
```

**Use case:** Iterate ranges and collections naturally, then cleanly bail out of deeply nested search loops.

## Functions & Functional Programming

### Functions with Defaults & Multiple Returns

Functions support typed parameters, default arguments (callable by name), variadics, and tuple-style multiple return values.

```
fn greet(name: str, greeting: str = "Hello") -> str {
    return f"{greeting}, {name}!";
}
greet("Bob", greeting: "Hi");

fn divmod(a: int, b: int) -> (int, int) {
    return a / b, a % b;
}
let q, r = divmod(17, 5);   // q=3, r=2
```

**Use case:** Define flexible APIs with optional configuration and return several results without wrapper structs.

### Closures & Higher-Order Functions

Anonymous functions use the `|args| body` syntax, capture their environment, and compose freely into higher-order functions.

```
fn make_adder(n: int) -> any { return |x| x + n; }
fn compose(f: any, g: any) -> any { return |x| f(g(x)); }

let add5 = make_adder(5);
let mul3 = |x| x * 3;
let add5_then_mul3 = compose(mul3, add5);
println(add5_then_mul3(10));   // 45
```

**Use case:** Build reusable transformation pipelines and callback-driven logic such as event handlers or comparators.

### Pipe Operator

The `|>` operator threads a value through a chain of functions, passing the left side as the first argument to the right — ideal for left-to-right data flow.

```
let result = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10]
    |> filter(|n| n % 2 == 0)
    |> map(|n| n * n)
    |> sum;
println(f"Sum of squares of evens: {result}");   // 220
```

**Use case:** Express multi-step data transformations as a readable, top-to-bottom pipeline instead of nested calls.

## Types, Objects & Generics

### Structs & Impl Blocks

Structs hold plain data; methods are attached separately via `impl` blocks, keeping data and behavior cleanly separable.

```
struct Point { x: float, y: float }

impl Point {
    fn distance(self, other: Point) -> float {
        let dx = self.x - other.x;
        let dy = self.y - other.y;
        return math.sqrt(dx*dx + dy*dy);
    }
}
```

**Use case:** Model lightweight value types like coordinates or records and attach geometry/utility methods to them.

### Classes, Inheritance & Interfaces

Full OOP: classes with constructors, `abstract` base classes, `extends` inheritance with `override`, and `interface` contracts.

```
interface Drawable {
    fn draw(self);
    fn area(self) -> float;
}

abstract class Shape {
    var color: str;
    abstract fn area(self) -> float;
}

class Circle extends Shape {
    var radius: float;
    fn new(r: float, color: str) -> Circle {
        return Circle { radius: r, color: color };
    }
    override fn area(self) -> float {
        return math.PI * self.radius * self.radius;
    }
}
```

**Use case:** Build polymorphic hierarchies (e.g. a list of shapes) where each subtype computes its own area.

### Operator Overloading

Classes can define `operator+`, `operator==`, `operator<`, and more to give domain types natural arithmetic and comparison semantics.

```
class Vec2 {
    var x: float;
    var y: float;
    fn operator+(self, other: Vec2) -> Vec2 {
        return Vec2 { x: self.x + other.x, y: self.y + other.y };
    }
}
let c = a + b;    // Vec2 { x: 4.0, y: 6.0 }
```

**Use case:** Make math-heavy types like vectors, matrices, or money behave like built-in numbers.

### Generics

Generic functions and classes parameterize over types with `<T>`, enabling reusable, type-safe containers and algorithms.

```
class Stack<T> {
    var items: []T;
    fn new() -> Stack<T> { return Stack { items: [] }; }
    fn push(var self, item: T) { self.items.push(item); }
    fn pop(var self) -> ?T {
        if self.items.isEmpty() { return none; }
        return some(self.items.pop());
    }
}
```

**Use case:** Implement one stack, queue, or linked-list type that works for any element type without duplication.

### Enums with Associated Data

Enums model fixed sets of variants, optionally carrying typed payloads — a foundation for algebraic data modeling.

```
enum Shape {
    Circle(float),
    Rectangle(float, float),
    Triangle(float, float, float),
}
let s = Shape.Circle(5.0);
let r = Shape.Rectangle(4.0, 6.0);
```

**Use case:** Represent a closed set of states or shapes where each case carries its own relevant data.

## Pattern Matching & Error Handling

### Match Expressions

`match` supports literal, range, or-patterns, tuple/struct destructuring, binding patterns, and `if` guards — and returns a value.

```
let label = match v {
    0        => "zero",
    1        => "one",
    2..=9    => "small",
    10..=99  => "medium",
    _        => "large",
};
```

**Use case:** Classify inputs or dispatch on enum variants exhaustively, with the compiler guarding against missed cases.

### Option Type (no null crashes)

The `?T` option type encodes "value or nothing" with `some(v)` and `none`, eliminating null-pointer errors. Optional chaining (`?.`) and null-coalescing (`??`) make access ergonomic.

```
fn find(items: []str, target: str) -> ?int {
    for i in 0..items.len() {
        if items[i] == target { return some(i); }
    }
    return none;
}
let name = user?.name ?? "Anonymous";
```

**Use case:** Safely represent lookups and optional fields that may be absent, forcing callers to handle the empty case.

### Result Type & the ? Propagation Operator

`Result<T, E>` makes failure explicit via `ok(v)` / `err(e)`. The `?` operator unwraps a result or returns the error early, chaining fallible calls cleanly.

```
fn process(a_str: str, b_str: str) -> Result<str, str> {
    let a = parse_num(a_str)?;
    let b = parse_num(b_str)?;
    let result = safe_divide(a, b)?;
    return ok(f"{a} / {b} = {result:.4f}");
}
```

**Use case:** Write parsing and I/O code where every step can fail, propagating errors without nested checks.

## Concurrency

### Goroutines & Channels

Launch lightweight background threads with `go` and communicate over typed, buffered channels using the `<-` send operator.

```
fn worker(id: int, ch: any) {
    for i in 0..3 {
        ch <- f"worker-{id} item-{i}";
        sleep(0.05);
    }
}
let ch = chan<str>(10);
go worker(1, ch);
go worker(2, ch);
let msg = recv(ch);
```

**Use case:** Implement producer-consumer pipelines and parallel workers that exchange data safely without shared-memory locks.

### Async / Await

Mark functions `async` and `await` their results for non-blocking I/O such as HTTP fetches.

```
async fn fetch_data(url: str) -> Result<str, str> {
    sleep(0.01);
    return ok(f"data from {url}");
}
let responses = await fetch_all(urls);
```

**Use case:** Fetch multiple network resources concurrently without blocking the main thread.

### Actors

The `actor` keyword defines isolated, thread-safe stateful units, instantiated with `spawn`, providing race-free state management.

```
actor Counter {
    var count: int;
    fn new(initial: int) -> Counter { return Counter { count: initial }; }
    fn increment(var self, n: int) { self.count += n; }
    fn get(self) -> int { return self.count; }
}
let c = spawn Counter.new(0);
```

**Use case:** Maintain shared mutable state (counters, caches) accessed from many goroutines without data races.

### Defer for Resource Cleanup

Deferred statements run in reverse (LIFO) order when the enclosing function returns, guaranteeing cleanup even on early exit.

```
fn with_cleanup(name: str) {
    defer println(f"  cleanup: {name} closed");
    defer println(f"  cleanup: {name} flushed");
    println(f"  working with {name}");
}
// runs: flushed, then closed
```

**Use case:** Reliably close files, release locks, or flush buffers no matter how a function returns.

## AI, Tensors & Machine Learning

### Native Tensors

First-class n-dimensional float tensors with factory constructors, element-wise arithmetic, broadcasting, reductions, reshaping, and linear algebra — no external dependencies.

```
let c = tensor.from([1.0, 2.0, 3.0]);
let d = c + tensor.ones([3]);
println(f"sum={c.sum()}, mean={c.mean()}");
let mat = tensor.from([1.0, 2.0, 3.0, 4.0, 5.0, 6.0]).reshape([2, 3]);
let A = tensor.from([[1, 2], [3, 4]]);
let C = A.matmul(tensor.from([[5, 6], [7, 8]]));   // [[19,22],[43,50]]
```

**Use case:** Build neural-network layers and numerical kernels with built-in matrix math instead of importing NumPy.

### Automatic Differentiation

The `ad` module computes exact gradients via forward-mode dual numbers, including chain-rule-aware transcendental functions.

```
let grad_x2 = ad.grad(|x| x * x, 3.0);          // 6.0
let grad_sin = ad.grad(|x| ad.sin(x), 0.0);     // 1.0
let grad_exp_x2 = ad.grad(|x| ad.exp(x * x), 1.0);
```

**Use case:** Train models or run optimization and physics simulations needing exact gradients without hand-deriving formulas.

### Lazy ML Pipelines

The `pipeline` module builds chainable, lazily-evaluated data flows for filtering, mapping, batching, shuffling, and sampling datasets.

```
let batches = pipeline.from(raw_samples)
    .map(|s| tensor.from(s))
    .map(|t| t / 255.0)        // normalize
    .shuffle()
    .batch(64)
    .collect();
```

**Use case:** Preprocess and batch training data for ML models in a single readable, deferred pipeline.

### Model I/O & Provenance

Save and load tensor weight maps in the native WKTM format, attach provenance metadata, and import external `GGUF` (llama.cpp) weights (F32/F16 tensors). ONNX inference is not built in; use `import python "onnxruntime"`.

```
model.save(weights, "my_model.wktm");
model.setMeta(weights, "author", "WakaDemo");
let loaded = model.load("my_model.wktm");
let llama = model.loadGGUF("llama-7b.gguf");
```

**Use case:** Persist trained checkpoints with metadata and load pretrained LLM or vision weights from standard formats.

### GPU Dispatch (OpenCL)

The `gpu` module detects OpenCL devices and runs compute kernels on NVIDIA, AMD, Intel, or Apple GPUs, falling back gracefully when unavailable.

```
if gpu.available() {
    let devices = gpu.devices();
    for d in devices { println(f"GPU: {d}"); }
    let result = gpu.run(kernel);
}
```

**Use case:** Offload heavy vectorized compute to the GPU while keeping a CPU fallback for portability.

### Built-in Statistics & Scikit-style ML

The `stats` module offers dependency-free descriptive statistics, and `ml` provides linear/ridge/logistic regression, k-means clustering and train/test splitting implemented natively (no scikit-learn needed).

```
println(f"Mean: {stats.mean(data):.3f}");
println(f"Correlation: {stats.correlation(xs, ys):.4f}");
let split = ml.trainTestSplit(X_data, y_data, test_size: 0.2);
let lr = ml.LinearRegression();
lr.fit(split[0], split[2]);
let km = ml.KMeans(3);
km.fit(cluster_data);
```

**Use case:** Run quick exploratory analysis and fit regression or clustering models directly in WakaWaka.

## Data & SQL Integration

### Injection-Safe SQL Literals

The `@sql`...`` literal connects via `sql.connect` and treats every `{variable}` as a bound parameter — string concatenation never happens, so SQL injection is impossible.

```
let db = sql.connect("sqlite:demo.db");
let min_age = 28;
let filtered = db.query(@sql`
    SELECT name, age, score FROM users
    WHERE age >= {min_age}
    ORDER BY score DESC
`);
for u in filtered { println(f"  {u.name}: {u.score}"); }
```

**Use case:** Query user-supplied filters against a database with zero risk of injection attacks.

### Atomic Transactions

`db.transaction` takes a closure that auto-commits on success and auto-rolls-back on error, keeping multi-statement updates consistent.

```
db.transaction(|tx| {
    tx.exec(@sql`UPDATE users SET score = score - {points} WHERE id = {from_id}`);
    tx.exec(@sql`UPDATE users SET score = score + {points} WHERE id = {to_id}`);
});
```

**Use case:** Perform safe transfers or balance updates that must all succeed or all fail together.

## Shell & Systems

### Shell Command Literals

The `$`...`` literal runs a shell command and captures stdout as a string, with chainable methods like `.trim()` and `.lines()`.

```
let cwd = $`pwd`.trim();
let listing = $`ls -la`.lines();
let wk_files = $`find examples -name "*.wk"`.trim().lines();
println(f"Found {wk_files.len()} .wk files");
```

**Use case:** Write glue and automation scripts that drive system tools and process their output natively.

### Safe Variable Interpolation

Variables interpolated into shell literals are auto-escaped, preventing command injection even with hostile input.

```
let filename = "my file.txt";
let content = $`cat {filename}`;       // spaces handled safely

let user_input = "'; rm -rf /; echo '";
$`echo {user_input}`;                  // no injection
```

**Use case:** Safely pass untrusted filenames or arguments to shell commands in build and ops tooling.

## Interop & Foreign Modules

### Python Imports & pyblock

Import any Python module with `import python` and call it directly, or embed raw Python with `pyblock` — variables flow both ways.

```
import python "numpy" as np;
let arr = np.array([1, 2, 3, 4, 5]);
println(f"Mean: {np.mean(arr)}");

let numbers = [1, 2, 3, 4, 5];
pyblock {
    import statistics
    result = f"Mean = {statistics.mean(numbers)}"
}
println(result);
```

**Use case:** Reuse the entire Python ecosystem (NumPy, pandas, scikit-learn) without leaving WakaWaka.

### Runtime FFI: Python, JVM & Node.js

The `py`, `jvm`, and `node` modules dynamically load runtimes via `dlopen` at runtime, each reporting `.available()` and gracefully degrading when absent.

```
if jvm.available() {
    let System = jvm.import("java.lang.System");
    let time = jvm.call(System, "currentTimeMillis");
    println(f"Java time: {time}");
}
```

**Use case:** Call into existing Java or Node.js libraries from compiled WakaWaka with zero build-time dependencies.

### Native Wakawaka Modules

Split code across files and import other `.wk` modules under a namespace; the compiler builds per-module namespace maps to avoid collisions.

```
import "mymath.wk" as mm;

fn main() {
    println(f"add(3, 4) = {mm.add(3, 4)}");
    println(f"PI = {mm.PI}");
}
main();
```

**Use case:** Organize a larger project into reusable library modules that work in both interpreted and compiled mode.

## Metaprogramming & Compile-Time

### Compile-Time Evaluation (comptime)

`comptime { ... }` blocks are evaluated at compile time, folding constant expressions into the binary for zero runtime cost.

```
const TWO_PI = comptime { 2 * 3.14159265358979 };
const BIG = comptime { 100 * 100 + 42 };
println(f"TWO_PI: {TWO_PI}");
```

**Use case:** Precompute lookup tables or derived constants once at build time rather than on every run.

### Macros

The `macro` keyword defines reusable code-expanding templates that are substituted at their call sites.

```
macro square(x) { x * x }
macro cube(x)   { x * x * x }

println(f"square(5) = {square(5)}");
println(f"cube(3) = {cube(3)}");
```

**Use case:** Eliminate boilerplate for small repeated expressions without function-call overhead.

### Gradual Type Checking

Types are inferred everywhere but can be annotated explicitly; `waka check` statically analyzes a program without running it.

```
let x: int = 42;
let y: float = 3.14;
let msg: str = "hello";
// Run: waka check examples/ai_demo.wk
```

**Use case:** Catch type errors in CI or pre-commit hooks while keeping rapid, annotation-light development.

## Built-in Web Server

### Dynamic .wk Pages

`waka serve` serves static files and executes `.wk` files as dynamic pages using `<?= expr ?>` output tags and `<?wk ... ?>` code blocks, with a familiar `request` object.

```
<h1>Hello, <?= request.GET.get("name") ?? "World" ?>!</h1>
<?wk let items = ["Apple", "Banana", "Cherry"]; ?>
<ul>
<?wk for item in items { ?>
  <li><?= item ?></li>
<?wk } ?>
</ul>
```

**Use case:** Stand up small dynamic web apps or admin pages with no external web framework, using PHP-style templating.

## AI Agents

### The `ai` module (Claude)

`ai.complete`, `ai.chat`, `ai.json` (structured output against a JSON schema) and `ai.agent` call the Claude Messages API directly from WakaWaka. `ai.agent` runs a tool-use loop in which ordinary WakaWaka functions are the tools; their JSON schemas come from the parameter annotations. When the model asks for several tools in one turn, they run at the same time on separate threads (results keep the model's order; pass `parallel: false` to run them one by one).

```
fn weather(city: str) -> str { return f"Sunny and 22C in {city}"; }

let r = ai.agent("Should I bring an umbrella in Paris today?", tools: [weather]);
println(r.text);
for step in r.steps { println(f"called {step.tool}({step.input}) -> {step.output}"); }

let person = ai.json("Extract: Ana is 34 and lives in Lisbon", schema: {
    "type": "object",
    "properties": {"name": {"type": "string"}, "age": {"type": "integer"}, "city": {"type": "string"}},
    "required": ["name", "age", "city"], "additionalProperties": false,
});
```

The default model is `claude-opus-5-5` (override with `model:`); `effort:`, `system:` and `max_tokens:` are passed through. Credentials come from `ant auth login` (browser sign-in), `ANTHROPIC_API_KEY` or `ANTHROPIC_AUTH_TOKEN`. Requests need network access (`--allow-net` under the sandbox).

The same four functions work with other providers through their OpenAI-compatible chat APIs. Select one per call with `provider:` or once with `ai.configure(provider:, model:, api_key:, base_url:)` or `WAKA_AI_PROVIDER`; responses have the same shape (`text`, `stop_reason`, `usage`, `steps`), and `ai.agent` runs the same tool loop.

| `provider:` | Key variable | Default model |
|---|---|---|
| `anthropic` (default) | `ANTHROPIC_API_KEY` / `ant auth login` | `claude-opus-5-5` |
| `xai` | `XAI_API_KEY` | `grok-4.7` |
| `deepseek` | `DEEPSEEK_API_KEY` | `deepseek-v4-pro` |
| `moonshot` | `MOONSHOT_API_KEY` | `kimi-k3` |
| `glm` (Z.ai) | `ZAI_API_KEY` or `ZHIPUAI_API_KEY` | `glm-5.4` (China endpoint: `base_url: "https://open.bigmodel.cn/api/paas/v4"`) |
| `openrouter` | `OPENROUTER_API_KEY` | none: pass `model:` |
| `openai` / `openai-compatible` | `OPENAI_API_KEY` | pass `model:` (and `base_url:` for compatible servers) |

```
ai.configure(provider: "deepseek");
let r = ai.agent("What's the weather in Lisbon?", tools: [weather]);
let k = ai.complete("Hi", provider: "openrouter", model: "mistralai/mistral-5-flash");
```

### Example: a browsing news agent

[`examples/news_agent.wk`](examples/news_agent.wk) gives a model two tools written in WakaWaka: `search_web` (DuckDuckGo HTML search) and `fetch_page` (RSS feeds become headline lists, HTML pages become plain text). It then asks for the latest US headlines. The model decides what to search for and which outlets to open, and returns a deduplicated list with sources, dates and links:

```
$ waka run --sandbox --allow-net --allow-env examples/news_agent.wk
News agent (anthropic) — browsing for the latest US headlines…

  [fetch_page] {url: https://feeds.npr.org/1001/rss.xml} -> 2034 chars
  [fetch_page] {url: https://rss.nytimes.com/services/xml/rss/nyt/US.xml} -> 2777 chars
  [search_web] {query: US news today} -> 1027 chars
  ...
1. ... — The New York Times (Dec 29, 2026) — https://www.nytimes.com/...
```

Pass a provider name to use another model: `waka run examples/news_agent.wk deepseek`.

### Machine-readable results

Every command an agent uses has a JSON mode:

```
$ waka run --json app.wk
{"ok":false,"exit_code":1,"stdout":"before\n","stderr":"","error":{"kind":"index","message":"index 5 out of bounds (length 3)","file":"app.wk","line":1,"col":25,"source":"fn inner(xs) { return xs[5]; }","stack":[{"fn":"outer","file":"app.wk","line":4},{"fn":"inner","file":"app.wk","line":2}]},"duration_ms":0.4,"truncated":false}

$ waka eval --json 'let xs = [1, 2, 3]; xs.map(|n| n * n)'
{"ok":true,"exit_code":0,"stdout":"","stderr":"","error":null,"value":"[1, 4, 9]","duration_ms":0.2,"truncated":false}

$ waka check --json app.wk      # diagnostics with severity, code, line, col, hint
$ waka fmt --json --stdout app.wk
```

Exit codes: `0` success, `1` runtime error or panic, `2` syntax/usage error, `3` `check` found errors, `124` time limit.

### Sandbox and limits

`--sandbox` denies shell commands, network, foreign-function interop and environment variables, and limits file access to the working and temp directories. Grant capabilities one by one with `--allow-shell`, `--allow-net`, `--allow-ffi`, `--allow-env`, `--allow-read[=PATH]`, `--allow-write[=PATH]` (or `--allow-all`). Bound a run with `--timeout SECONDS`, `--max-memory MB`, `--max-output BYTES` and `--max-steps N`; `--seed N` makes `rand` deterministic. Denials are reported as `permission` errors that say which flag would allow the operation.

### MCP server

`waka mcp` speaks the Model Context Protocol over stdio, so any MCP client can run, evaluate, check and format WakaWaka code. Register it with command `waka` and argument `mcp` (for Claude Code: `claude mcp add waka -- waka mcp`). Tools:

| Tool | Purpose |
|---|---|
| `waka_run` | Run `code` or a `file` in a fresh sandboxed process (args, stdin, timeout, `allow` capabilities, cwd) |
| `waka_eval` | Evaluate code in a persistent named session (state survives between calls) |
| `waka_reset` | Discard a session |
| `waka_check` | Static diagnostics without running |
| `waka_format` | Format source, comments preserved |
| `waka_docs` | Language and library reference by topic |

Code runs sandboxed by default; pass `"sandbox": false` or `"allow": ["net", "shell"]` to grant more.

### JSON-lines REPL and built-in docs

`waka repl --jsonl` keeps one interpreter alive and answers one JSON request per line (`{"id": 1, "code": "...", "timeout": 10}`, or raw code) with `{"id", "ok", "value", "stdout", "stderr", "error", "duration_ms"}`. `waka doc <topic>` (or `waka doc all`) prints a compact language and standard-library reference; `waka doc stdlib` is generated from the running binary, so it always matches it.

## Embedding in apps (iOS, Android, desktop)

`libwaka` is the interpreter as a library with a small C API (`libwaka.h`), packaged for iOS and macOS (`WakaKit`, a Swift package) and for Android (an AAR with a Java/Kotlin wrapper). An app can run scripts written by users, downloaded with content or produced by an LLM. They run inside the same sandbox as `waka run --sandbox`, and the app decides which capabilities and directories each session gets.

| Package | Platforms | Contents |
|---|---|---|
| `WakaKit-<version>.zip` | iOS 13+ (device + simulator), macOS 11+ | Swift package: `WakaKit` wrapper + `CWaka.xcframework` |
| `waka-<version>-android.aar` | Android 7+ (arm64-v8a, armeabi-v7a, x86_64, x86) | `com.vernallworks.waka.Waka` + `libwaka.so` (16 KB page aligned) |
| `waka-<version>-apple.xcframework.zip` | iOS, macOS | The C library alone, for Objective-C/C/C++ apps |
| `make lib` / CMake target `libwaka` | Linux, macOS, Windows | `build/libwaka.a` and a shared library exporting only `libwaka.h` |

### Concepts

- **Sessions:** variables, functions and imports persist across `eval` calls until `reset`.
- **Results:** every result is JSON: `ok`, `value` (repr), `value_json` (the value as JSON), `stdout`, `stderr`, `error` (kind, message, line, column, stack) and `duration_ms`.
- **Sandbox:** on by default. There is no shell, network, FFI or environment access, and file access covers only the directories you list plus the temp directory. Per-call `timeout`, `max_memory`, `max_output` and `max_steps` limits apply, and `interrupt()` stops a running script from any thread.
- **Host functions:** expose app functionality to scripts as global functions. Arguments and results travel as JSON.
- **HTTP transport:** the app supplies one, because iOS and Android apps have neither libcurl nor a `curl` program. `WakaKit` ships a `URLSession` transport and the Android wrapper an `HttpURLConnection` transport. The `http` and `ai` modules then work unchanged, LLM agents included.
- **Threads:** calls block, are thread-safe, and run on an internal interpreter thread with a large stack.
- **No shell commands on iOS:** apps there may not start other programs.

### iOS and macOS (Swift)

```swift
import WakaKit

Waka.useURLSession()
let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
let waka = try Waka(config: .init(allowNetwork: true, writeDirectories: [docs], timeout: 30))
try waka.register("appVersion") { _ in Bundle.main.infoDictionary?["CFBundleShortVersionString"] }

let r = waka.eval("let v = appVersion(); [v, [1, 2, 3].map(|n| n * n)]")
print(r.valueJSON ?? "", r.error?.message ?? "")
```

### Android (Kotlin or Java)

```kotlin
import com.vernallworks.waka.Waka

Waka.useDefaultHttpTransport()                       // needs the INTERNET permission
Waka(Waka.Config().allowNet(true).writeDir(filesDir.path).tempDir(cacheDir.path).timeout(30.0)).use { waka ->
    waka.register("deviceModel") { _ -> "\"${android.os.Build.MODEL}\"" }   // JSON in, JSON out
    val json = waka.eval("let m = deviceModel(); f\"Running on {m}\"")         // run off the main thread
    val value = org.json.JSONObject(json).opt("value_json")
}
```

Add the AAR with `implementation(files("libs/waka-<version>-android.aar"))`.

### C

```c
#include "libwaka.h"

waka_config cfg;
waka_config_init(&cfg);                  /* sandboxed */
cfg.timeout = 5;
waka_vm *vm = waka_new(&cfg);
char *r = waka_eval(vm, "let x = 6 * 7; x", 0);
/* {"ok":true,"value":"42","value_json":42,"stdout":"","stderr":"","error":null,...} */
waka_string_free(r);
waka_free(vm);
```

The whole API is documented in [`src/libwaka.h`](src/libwaka.h): `waka_new`, `waka_eval`, `waka_reset`, `waka_check`, `waka_format`, `waka_interrupt`, `waka_register_function`, `waka_set_output_handler`, `waka_set_http_handler`. Build the Apple packages with `scripts/build-apple.sh` (macOS with Xcode) and the AAR with `scripts/build-android-lib.sh` (Android NDK + JDK).

### Sample apps

[`examples/apps`](examples/apps) has **Waka Playground**, a sample app for iOS (SwiftUI + `WakaKit`) and Android (Jetpack Compose + the AAR). It has a code editor with eight examples, Run and Stop buttons, live output and a settings screen. It shows host functions (`device()`, `documentsDir()`, `secret()`), files in the app's own folder, a sandbox refusal, HTTP through the platform's networking, and an `ai.agent` headlines agent. Both apps have unit and UI tests that run in CI on a simulator and an emulator.

## Building for macOS, Linux & Windows

WakaWaka is written in portable C99 with no third-party dependencies: the interpreter, garbage collector, regex engine, YAML/JSON/CSV parsers, hashing, tensors and ML models are all part of the source tree. Optional integrations are loaded at runtime only when used: `libsqlite3` for `sql`, `libcurl` (or the `curl` command) for HTTPS, `libpython3` for Python interop, OpenCL for `gpu`, and `node`/`java`/`swift` executables for those bridges.

### Prebuilt downloads

Single-file `waka` binaries for Linux (x86_64, aarch64; glibc 2.17+), macOS (Apple Silicon, Intel), Windows (x86_64) and Android (aarch64, x86_64; Android 7+) are on the GitHub Release and <https://vernallworks.com/downloads.php>. Rename the download to `waka` (`waka.exe` on Windows), make it executable (`chmod +x waka`), and put it on your PATH.

**Tip:** The binaries are not code-signed. On macOS, clear the download quarantine with `xattr -d com.apple.quarantine waka`; on Windows, SmartScreen may ask you to confirm the first run.

### From source

```
make                 # Linux / macOS (gcc or clang) -> ./waka
make test            # run the test suite
make test-asan       # sanitizers + garbage-collector stress
build.bat            # Windows, from a Visual Studio Developer Command Prompt -> waka.exe
make CC=x86_64-w64-mingw32-gcc EXE=.exe    # Windows with MinGW
cmake -B build && cmake --build build      # any platform with CMake
make CC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android24-clang   # Android
```

### Android

The Android binaries run from a terminal app such as Termux, from `adb shell` (copy to `/data/local/tmp`), or bundled inside an app and started as a process. Shell literals use `/system/bin/sh` when `/bin/sh` is absent, and the temp directory falls back to `/data/local/tmp` when `TMPDIR` is unset. In Termux you can also build from source with `pkg install clang make && make`.

iOS does not allow apps to start other programs, so there is no iOS command-line binary. To run WakaWaka inside an iOS (or Android) app, use the embeddable library: see [Embedding in apps](#embedding-in-apps-ios-android-desktop).

### Standalone executables

`waka build app.wk -o app` copies the `waka` executable and embeds `app.wk` plus every `.wk` file it imports. The result runs on any machine of the same OS and architecture with no compiler, interpreter or files next to it; command-line arguments go to the program (`os.args()`). On macOS the program is stored in a reserved region of the binary (up to 1 MB of source) and the output is ad-hoc signed with `codesign`.

### Automated builds (GitHub Actions)

`.github/workflows/build.yml` builds on `ubuntu-22.04` and `ubuntu-22.04-arm` (inside manylinux2014 containers, so the binary needs only glibc 2.17; also tested on Debian 11), `macos-latest`, `macos-15-intel` and `windows-latest` (MSVC), cross-compiles Android aarch64/x86_64 binaries with the NDK and runs the test suite on an Android emulator, and builds the embeddable library: its C test runs on Linux, macOS, under ASan with GC stress, on the Android emulator and in the iOS simulator; the Java wrapper is tested on the emulator and the Swift package on macOS and the iOS simulator. A `v*` tag also attaches `WakaKit`, the Apple xcframework and the Android AAR. Each binary runs the test suite and smoke tests away from the source tree (`run`, `check`, `eval --json`, the sandbox, `build` plus running the result, and an MCP round trip); a sanitizer job runs the tests under ASan/UBSan with a garbage collection every few allocations. A `v*` tag attaches the binaries, with SHA-256 files, to the GitHub Release.

### Changes from 1.x (Python implementation)

- f-string format specs are honoured (`{x:.2f}` used to print the full value), matching the documentation.
- `defer` runs when the enclosing function returns (it used to run at the end of each block).
- Instances print as `Point { x: 1.0, y: 2.0 }` instead of `<Point>`; enum variants print as `Circle(5.0)`.
- Calling a function with too many arguments, a missing argument or an unknown keyword is now an error.
- Integers are 64-bit; overflow is reported as an error instead of growing into a big integer.
- New syntax: `import` inside functions, destructuring (`let a, b = ...`, `a, b = b, a`, `for k, v in m`), `in` / `not in` / `is`, `||` and `fn(x) { }` closures, spreads (`f(..args)`, `[..a, ..b]`), list/map `+`, negative indexing.
- `ml` models are native; `DataFrame` and `plot` are native (plots are written as SVG); `model.loadONNX` is no longer built in.
- The 1.x C transpiler (`runtime/`, `bootstrap/`) is superseded by `waka build`; both directories are kept for reference.

## Documentation

Full documentation: <https://vernallworks.com/docs-wakawaka.php>

## License

See the `LICENSE` file.
