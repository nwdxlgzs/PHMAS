# PHMAS Demo VM — API 参考手册

## 1. PAL 平台抽象层（实例化）

```c
typedef struct pal_t { void* heap; } pal_t;

pal_t* pal_create(void* heap);   // heap=NULL → 系统 calloc 回退
void   pal_destroy(pal_t* pal);
void   pal_free(pal_t* pal, void* ptr);
```

### 线程

```c
pal_thread_t* pal_thread_create(pal_t* pal, void (*entry)(void*), void* arg, size_t stack_size);
void          pal_thread_join(pal_thread_t* t);
void          pal_thread_detach(pal_thread_t* t);   // 线程退出时自清理
void          pal_thread_yield(void);
pal_thread_t* pal_thread_self(pal_t* pal);
```

### 互斥锁（非递归）

```c
pal_mutex_t* pal_mutex_create(pal_t* pal);
void pal_mutex_lock(pal_mutex_t* m);
int  pal_mutex_trylock(pal_mutex_t* m);  // 0=成功
void pal_mutex_unlock(pal_mutex_t* m);
void pal_mutex_destroy(pal_mutex_t* m);
```

### 条件变量

```c
pal_cond_t* pal_cond_create(pal_t* pal);
void pal_cond_wait(pal_cond_t* c, pal_mutex_t* m);  // 必须 while 循环防虚假唤醒
void pal_cond_signal(pal_cond_t* c);
void pal_cond_broadcast(pal_cond_t* c);
void pal_cond_destroy(pal_cond_t* c);
```

### 原子操作（无状态）

```c
typedef struct { volatile uint32_t value; } pal_atomic32_t;
uint32_t pal_atomic_load/store/fetch_add/fetch_sub/cas/inc/dec(pal_atomic32_t*);
```

### 时间（无状态）

```c
uint64_t pal_time_ms(void);
uint64_t pal_time_us(void);
void     pal_sleep_ms(uint32_t ms);
```

---

## 2. GC 垃圾回收器

```c
GC_Instance* gc_create(pal_t* pal, const GC_Allocator* allocator, size_t heap_size);
void gc_destroy(GC_Instance* gc);

// 类型描述符
void gc_register_type(GC_Instance* gc, const GC_TypeDescriptor* desc);
// desc.flags: GC_TYPE_HAS_CUSTOM_TRACER → desc.custom_tracer(gc, obj)

// 分配 (三层路由: slab <2KB / large 2-64KB / mmap ≥64KB)
void* gc_alloc(GC_Instance* gc, size_t size, uint32_t type_id);
void* gc_alloc_mmap(GC_Instance* gc, size_t size, uint32_t type_id);

// GC 控制
void   gc_add_root(GC_Instance* gc, void* obj);
void   gc_remove_root(GC_Instance* gc, void* obj);
void   gc_mark_object(GC_Instance* gc, void* obj);
size_t gc_force(GC_Instance* gc);
void   gc_set_threshold(GC_Instance* gc, double threshold);  // 默认 0.75

// STW (二代计数器屏障, 消除 TOCTOU)
void   gc_safepoint_enter(GC_Instance* gc, volatile uint32_t* gen);
void   gc_thread_enter_blocking / leave_blocking(GC_Instance* gc);
```

---

## 3. VM 虚拟机

```c
VM_Instance* vm_create(void* pool_base, size_t pool_size);
VM_Instance* vm_create_with_config(void* pool_base, size_t pool_size, const VM_Config* cfg);
void vm_destroy(VM_Instance* vm);

// 执行
int  vm_execute_string(VM_Instance* vm, const char* source, const char* filename);
int  vm_execute_file(VM_Instance* vm, const char* path);

// 字节码序列化 (.pdc 格式)
int         vm_dump_bytecode(FuncProto* proto, const char* path);
FuncProto*  vm_load_bytecode(VM_Instance* vm, const char* path);

// 原生函数
int  vm_register_native(VM_Instance* vm, const char* name, NativeFunc func);
void vm_register_natives(VM_Instance* vm);  // 注册 56 个内置函数
```

### 配置

```c
typedef struct {
    size_t heap_size;            // 默认 64MB
    size_t thread_stack_size;    // 默认 128KB
    double gc_threshold;         // 默认 0.75
    uint32_t safepoint_interval; // 默认 200
} VM_Config;
```

---

## 4. 内置函数 (56 个)

### I/O: `print`, `println`, `read_line`
### 转换: `str`, `int`, `float`, `typeof`
### 字符串: `str_upper/lower/trim/split/join/contains/starts_with/ends_with/replace`
### 数学: `math_abs/min/max/sqrt/sin/cos/tan/floor/ceil/round/random/log/log2/log10`
### 数组/Map: `len`, `push`, `pop`, `array_contains/reverse`, `map_keys/contains/remove/clear`
### 并发: `thread_create/join`, `mutex_create/lock/unlock/trylock`
### 系统: `time_ms/us`, `sleep`, `system_env/exit`, `gc_force/stats`
### 文件: `file_read/write/exists`
### 错误/调试: `throw`, `panic`, `debug_typeof`

---

## 5. 完整示例

```c
#include "vm/vm.h"
#ifdef _WIN32
#include <windows.h>
#define POOL_ALLOC(sz) VirtualAlloc(NULL,sz,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE)
#define POOL_FREE(p)   VirtualFree(p,0,MEM_RELEASE)
#else
#include <sys/mman.h>
#define POOL_ALLOC(sz) mmap(NULL,sz,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0)
#define POOL_FREE(p,sz) munmap(p,sz)
#endif

int main() {
    size_t sz = 64*1024*1024;
    void* pool = POOL_ALLOC(sz);
    VM_Instance* vm = vm_create(pool, sz);

    // 编译执行
    vm_execute_string(vm, "print(\"Hello PHMAS!\");", "<main>");

    // 编译→保存字节码→加载执行
    Compiler c; compiler_init(&c, vm, "var x=42; print(x);", "<t>");
    FuncProto* p = compiler_compile(&c);
    vm_dump_bytecode(p, "test.pdc");
    FuncProto* loaded = vm_load_bytecode(vm, "test.pdc");
    // ... execute loaded ...

    vm_destroy(vm);
    POOL_FREE(pool, sz);
}
```
