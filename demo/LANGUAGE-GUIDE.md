# PHMAS Demo Script (.pds) — 语言参考

动态类型、带 GC 的脚本语言。源码文件 `.pds`，编译后字节码 `.pdc`。

## 1. 类型

`nil` `bool` `int`(64位) `float`(64位) `string`(UTF-8不可变) `array` `map` `function` `mutex` `thread`

- `int/float` 互转: `int+float→float`, `int/int→float`
- `string+any→string`
- `nil+any` → panic
- `int == float` 跨类型数值比较
- falsy: `nil false 0 0.0`; truthy: 其他

## 2. 语法

```pds
// 变量（全局变量表，最多 256 个）
var x = 42;                     // 声明+初始化
x = x + 1;                      // 赋值 (+= -= *= /= 复合赋值)

// 条件
if (x > 0) { ... } else { ... }  // if/else
if (x > 10) { ... } else if (x > 3) { ... }  // else { if } 嵌套

// 循环
while (cond) { break; continue; }  // while + break/continue

// for C风格（完整支持: break / continue / 嵌套）
for (var i = 0; i < 10; i = i + 1) { print(i); }
for (;;) { ... }  // 无限循环

// for-in 迭代（完整支持: break / continue / 嵌套）
for (var x in [1,2,3]) { print(x); }
for (x in array) { print(x); }

// 函数 + 递归
def add(a, b) { return a + b; }   // 函数定义、递归调用均正常
def fib(n) { if(n<=1){return n;} return fib(n-1)+fib(n-2); }

// 匿名函数/闭包（基础可用，上值捕获）
var double = fn(x) { return x * 2; };

// 异常
try { risky(); } catch (e) { print(e); }  // try/catch
throw "error";  panic("fatal");           // throw/panic
```

## 3. 运算

| 优先级 | 运算符 | 结合性 |
|:---|:---|:---|
| 1 (最高) | `()` 括号 | — |
| 2 | `**` 幂 | 右结合 |
| 3 | `-`(负) `!` `~` 一元 | 右结合 |
| 4 | `* / %` | 左结合 |
| 5 | `+ -` | 左结合 |
| 6 | `<< >> >>>` 移位 | 左结合 |
| 7 | `&` | 左结合 |
| 8 | `^` | 左结合 |
| 9 | `\|` | 左结合 |
| 10 | `< <= > >=` 比较 | 左结合 |
| 11 | `== !=` 相等 | 左结合 |
| 12 | `&&` 逻辑与(短路) | 左结合 |
| 13 | `\|\|` 逻辑或(短路) | 左结合 |
| 14 (最低) | `=` `+= -= *= /=` 赋值 | 右结合 |

关键语义说明:
- `-2**2` = `-(2**2)` = `-4`（`**` 优先级高于一元 `-`）
- `2**3**2` = `2**(3**2)` = `512`（`**` 右结合）
- `1|2&3` = `1|(2&3)` = `3`（`&` 优先级高于 `|`）
- `1<<2&8` = `(1<<2)&8` = `0`（移位优先级高于 `&`）
- `1<2&&3>0` = `(1<2)&&(3>0)` = `true`（比较优先级高于逻辑）
- `true||false&&true` = `true||(false&&true)` = `true`（`&&` 优先级高于 `||`）
- 位运算完整链: `<< >> >>>` > `&` > `^` > `|`

## 4. 容器

```pds
var a = [1,2,3];        // 数组字面量（多元素支持）
a[0];                    // 索引访问
push(a, 4);  pop(a);    // push/pop
len(a);                  // 长度
array_contains(a,2);     // 包含判断
array_reverse(a);        // 反转

var m = {"k":"v"};       // 映射字面量（多键值对支持）
m["k"];                  // 字符串键查找（FNV 哈希）
m["new"] = 1;            // 索引赋值
len(m);                  // 长度
map_contains(m,"k");     // 包含判断
map_remove(m,"k");       // 移除键
map_clear(m);            // 清空
map_keys(m);             // 获取所有键
```

## 5. 字符串

```pds
str_upper(s), str_lower(s), str_trim(s)
str_contains(s, sub), str_starts_with(s, p), str_ends_with(s, p)
str_replace(s, old, new)
str_split(s, delim) → array
str_join(arr, sep) → string
```

## 6. 并发

```pds
var mu = mutex_create();
def worker(id) { mutex_lock(mu); print(id); mutex_unlock(mu); }
var t = thread_create(worker, 1);
thread_join(t);
mutex_trylock(mu) → bool
```

## 7. 系统 & 文件

```pds
time_ms(), time_us(), sleep(ms)
system_env("PATH"), system_exit(0)
gc_force() → int, gc_stats() → map
file_read(path) → string, file_write(path, content) → bool, file_exists(path) → bool
```

## 8. 字节码序列化

```pds
// VM C API:
FuncProto* p = compiler_compile(&c);
vm_dump_bytecode(p, "prog.pdc");       // 保存
FuncProto* loaded = vm_load_bytecode(vm, "prog.pdc");  // 加载
```

.pdc 二进制格式: `Magic("PHMD") Version(1) Name Code[] Constants[]`

## 9. 字节码指令集 (50+ opcodes)

32位编码 `[op:8|operand:24]`

| 类 | 指令 |
|:---|:---|
| 常量 | PUSH_CONST PUSH_NIL PUSH_TRUE PUSH_FALSE PUSH_INT PUSH_INT64 |
| 栈 | POP POPN DUP SWAP |
| 变量 | LOAD_LOCAL STORE_LOCAL LOAD_GLOBAL STORE_GLOBAL |
| 算术 | ADD SUB MUL DIV MOD POW NEG |
| 位 | BIT_AND BIT_OR BIT_XOR BIT_NOT SHL SHR USHR |
| 比较 | EQ NEQ LT LE GT GE |
| 逻辑 | NOT |
| 跳转 | JMP JMP_IF_FALSE JMP_IF_TRUE LOOP |
| 调用 | CALL RET RET_NIL |
| 对象 | NEW_ARRAY NEW_MAP INDEX_GET INDEX_SET ARRAY_PUSH ARRAY_POP |
| 闭包 | CLOSURE LOAD_UPVALUE STORE_UPVALUE CLOSE_UPVALUE |
| 原生 | CALL_NATIVE |
| GC | SAFEPOINT |
| 调试 | LINE |
| 终止 | HALT |