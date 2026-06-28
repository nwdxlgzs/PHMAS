# PHMAS Demo VM — 多平台栈式字节码虚拟机

基于 [PHMAS](../) (Private Heap Memory Allocation System) 构建的**实例化**栈式字节码虚拟机，搭载解耦式 Mark-Sweep GC。支持 Windows / WSL (Linux) / macOS。

## 快速开始

```bash
cd PHMAS && make              # → libphmas.a
cd demo && make               # → pds (CLI) + test_runner
make test                     # 153 项测试
```

## 命令行工具 (`pds`)

独立的 `.pds` 脚本解释器。**注意：每条语句必须以 `;` 结尾。**

```bash
# 交互式 REPL
./pds

# 执行脚本文件
./pds hello.pds

# 编译为字节码
./pds -c hello.pds -o hello.pdc

# 加载并执行字节码
./pds -r hello.pdc

# 单行表达式求值（需要分号）
./pds -e "print(2+3);"
./pds -e "var x=10; var y=20; println(x+y);"

# 函数定义与递归
./pds -e "def fib(n){ if(n<=1){return n;} return fib(n-1)+fib(n-2); } println(fib(10));"

# 自定义内存池大小 (MB) 和 GC 阈值
./pds --pool-size 128 --gc-threshold 0.5 hello.pds
```

### 完整选项

| 选项 | 说明 |
|:---|:---|
| `-h, --help` | 显示帮助 |
| `-v, --version` | 显示版本 |
| `-c <file>` | 编译 `.pds` → `.pdc` |
| `-r <file>` | 加载并执行 `.pdc` |
| `-e <expr>` | 单行表达式求值（语句以 `;` 分隔） |
| `-o <file>` | 指定输出文件 (与 `-c` 配合) |
| `--pool-size <MB>` | 内存池大小，默认 64 |
| `--gc-threshold <0-1>` | GC 触发阈值，默认 0.75 |
| `--debug` | 启用调试模式 |

### REPL 命令

| 命令 | 说明 |
|:---|:---|
| `/quit`, `/q` | 退出 |
| `/help`, `/h` | 显示 REPL 命令列表 |
| `/gc` | 强制执行一次 GC |
| `/stats` | 显示 GC 统计信息 |

## 架构

```
.pds 脚本 ──→ 编译器(Lexer→Parser) ──→ 字节码(.pdc) ──→ Dispatch Loop
                                  │
                  ┌───────────────┘
                  ▼
            GC (Mark-Sweep + 泛型遍历)
                  │
                  ▼
            PAL 实例 (线程/互斥锁/条件变量)
           ╱        ╲
     PHMAS 堆    Win32/POSIX
```

## 实例化管理

所有子系统均为**实例化**设计，零全局状态：

```c
pal_t*       pal = pal_create(heap);
GC_Instance* gc  = gc_create(pal, &allocator, heap_size);
VM_Instance* vm  = vm_create(pool, size);   // 内含 pal + gc + phmas_t
```

## 内存铁律

**全项目使用 PHMAS**，零系统 malloc/calloc/free：

| 模块 | 分配方式 |
|:---|:---|
| PAL 实例 + 内部结构 | `phmas_malloc` via `pal_create(heap)` |
| GC 内部 (mark stack, page meta) | `allocator.alloc` → PHMAS |
| VM 实例, type descriptors | `phmas_malloc` |
| 线程栈 | `phmas_mmap` (页对齐零元数据) |
| 字节码/常量池/临时缓冲区 | `phmas_malloc` |

## 目录

```
demo/
├── README.md / API-GUIDE.md / LANGUAGE-GUIDE.md
├── main.c           (CLI 入口)
├── pal/             (平台抽象层 — 实例化)
├── gc/              (Mark-Sweep GC)
├── vm/              (VM + 字节码序列化)
└── tests/           (153 项测试 + 9 个 .pds 脚本)
```

## 语言特性（运行时验证）

| 特性 | 状态 | 说明 |
|:-----|:-----|:-----|
| `var` 变量声明/赋值 | ✅ | 全局变量表，最多 256 个 |
| `if` / `else` | ✅ | 含嵌套 `else { if }` 实现 `else if` |
| `while` 循环 + `break` / `continue` | ✅ | 递归函数已验证 |
| `def` 命名函数 + 递归 | ✅ | `fib(10)=55` 验证通过 |
| `fn` 匿名函数/闭包 (基础) | ✅ | 无上值捕获的闭包可运行 |
| `return` | ✅ | 含隐式 `return nil` |
| 算术/位运算/比较/逻辑短路 | ✅ | 40+ 优先级测试通过 |
| 字符串拼接、`[]` 索引 | ✅ | `"hello"+" world"` |
| 数组字面量、push/pop/索引/len | ✅ | `[1,2,3]`, `push(a,4)` |
| Map 字面量、键查找 | ✅ | `{"k":"v"}`, `m["k"]` |
| `try` / `catch` / `throw` | ✅ | MVP 异常处理 |
| 内置函数 (40+) | ✅ | I/O、字符串、数学、并发、系统 |
| `for` C 风格 (init; cond; incr) | ✅ | break/continue 支持，嵌套可用 |
| `for-in` 迭代 | ✅ | break/continue 支持，嵌套可用 |
| 闭包上值捕获 | ⚠️ | MVP 存根，`fn(){n=n+1}` 尚未捕获 |

## 测试

| 平台 | 结果 |
|:---|:---|
| Windows (MinGW) | 153/153 ✅ |
| WSL (Linux) | 153/153 ✅ |

## 已知限制

- 上述 ✅ 标记的特性均已通过 153 项测试及运行时压力验证
- 闭包上值捕获 (`fn` 内引用外层局部变量)：MVP 阶段，上值尚未正确链接
- 表达式语句必须以 `;` 结尾（与 JavaScript 不同，不允许省略分号）
- 字符串仅支持双引号 `"`，不支持单引号 `'`
- `panic` 后线程终止但 VM 继续运行（无 `longjmp` 错误恢复）
