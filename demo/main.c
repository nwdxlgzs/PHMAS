/**
 * PHMAS Demo VM — CLI Tool (pds)
 *
 * Standalone command-line interpreter for the .pds scripting language.
 * Supports: REPL mode, file execution, bytecode compilation, expression eval.
 *
 * Usage:
 *   pds                    Start REPL
 *   pds script.pds         Execute a .pds source file
 *   pds -c script.pds      Compile .pds → .pdc bytecode
 *   pds -r script.pdc      Load and execute .pdc bytecode
 *   pds -e "expr"          Evaluate a single expression
 *   pds -h                 Show help
 *   pds -v                 Show version
 *
 * Build: make pds  (in demo/ directory)
 */

#include "vm/vm.h"
#include "vm/compiler.h"
#include "../include/phmas/phmas.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <io.h>       /* _isatty, _fileno */
#else
#include <unistd.h>   /* isatty, fileno */
#endif

/* ================================================================
 * Platform pool allocation
 * ================================================================ */

#ifdef _WIN32
#include <windows.h>
#define POOL_ALLOC(sz) VirtualAlloc(NULL, sz, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)
#define POOL_FREE(p, sz) VirtualFree(p, 0, MEM_RELEASE)
#else
#include <sys/mman.h>
#define POOL_ALLOC(sz) mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)
#define POOL_FREE(p, sz) munmap(p, sz)
#endif

#define DEFAULT_POOL_SIZE (64 * 1024 * 1024)  /* 64 MB */

/* ================================================================
 * CLI version
 * ================================================================ */

#define PDS_VERSION "1.0.0"
#define PDS_NAME    "PHMAS Demo VM (pds)"

/* ================================================================
 * Help text
 * ================================================================ */

static void print_help(const char* prog) {
    printf("%s v%s — %s\n\n", PDS_NAME, PDS_VERSION,
           "A bytecode VM with Mark-Sweep GC built on PHMAS");
    printf("Usage:\n");
    printf("  %s                        Start interactive REPL\n", prog);
    printf("  %s <script.pds>           Execute a .pds source file\n", prog);
    printf("  %s -c <script.pds>        Compile .pds to .pdc bytecode\n", prog);
    printf("  %s -r <script.pdc>        Load and execute .pdc bytecode\n", prog);
    printf("  %s -e <expression>        Evaluate a single expression\n", prog);
    printf("  %s -h, --help             Show this help\n", prog);
    printf("  %s -v, --version          Show version\n", prog);
    printf("\nOptions:\n");
    printf("  --pool-size <MB>          Set memory pool size (default: 64)\n");
    printf("  --gc-threshold <0.0-1.0>  Set GC trigger threshold (default: 0.75)\n");
    printf("  --debug                   Enable debug mode (line tracking)\n");
    printf("\nExamples:\n");
    printf("  %s hello.pds              Run a script\n", prog);
    printf("  %s -c hello.pds -o hello.pdc   Compile to bytecode\n", prog);
    printf("  %s -r hello.pdc           Run compiled bytecode\n", prog);
    printf("  %s -e \"print(2+3);\"       Evaluate an expression\n", prog);
}

/* ================================================================
 * REPL — Read-Eval-Print Loop
 * ================================================================ */

static void repl_run(VM_Instance* vm) {
    char line[4096];
    char accum[65536]; /* accumulated multi-line input */
    int accum_len = 0;

    printf("%s v%s REPL\n", PDS_NAME, PDS_VERSION);
    printf("Type '/help' for commands, '/quit' to exit.\n");
    printf("Multi-line: end with ';' for statements, or close unmatched {[( )]}.\n\n");

    for (;;) {
        const char* prompt = (accum_len > 0) ? "... " : ">>> ";
        printf("%s", prompt);
        fflush(stdout);

        if (!fgets(line, sizeof(line), stdin)) {
            printf("\n");
            break;
        }

        /* Strip trailing newline, updating len accordingly */
        size_t len = strlen(line);
        if (len > 0 && line[len - 1] == '\n') { line[--len] = '\0'; }
        if (len > 0 && line[len - 1] == '\r') { line[--len] = '\0'; }

        /* Skip empty lines (only in non-multiline mode) */
        if (line[0] == '\0' && accum_len == 0) continue;

        /* REPL commands — only in single-line mode */
        if (line[0] == '/' && accum_len == 0) {
            if (strcmp(line, "/quit") == 0 || strcmp(line, "/q") == 0) {
                printf("bye.\n"); fflush(stdout); break;
            }
            if (strcmp(line, "/help") == 0 || strcmp(line, "/h") == 0) {
                printf("REPL commands:\n");
                printf("  /quit, /q    Exit the REPL\n");
                printf("  /help, /h    Show this help\n");
                printf("  /gc          Force a GC cycle\n");
                printf("  /stats       Show GC statistics\n");
                fflush(stdout); continue;
            }
            if (strcmp(line, "/gc") == 0) {
                size_t freed = gc_force(vm->gc);
                printf("GC: freed %zu bytes\n", freed);
                fflush(stdout); continue;
            }
            if (strcmp(line, "/stats") == 0) {
                GC_Stats stats;
                gc_get_stats(vm->gc, &stats);
                printf("GC stats:\n");
                printf("  heap_size:        %zu\n", stats.heap_size);
                printf("  bytes_allocated:  %zu\n", stats.bytes_allocated);
                printf("  bytes_live:       %zu\n", stats.bytes_live);
                printf("  bytes_freed:      %zu\n", stats.bytes_freed);
                printf("  object_count:     %u\n",  stats.object_count);
                printf("  page_count:       %u\n",  stats.page_count);
                printf("  last_gc_time_us:  %llu\n", (unsigned long long)stats.last_gc_time_us);
                printf("  total_gc_time_us: %llu\n", (unsigned long long)stats.total_gc_time_us);
                printf("  max_pause_us:     %llu\n", (unsigned long long)stats.max_pause_us);
                fflush(stdout); continue;
            }
            printf("Unknown command: %s (try /help)\n", line);
            fflush(stdout); continue;
        }

        /* Accumulate line for multi-line input */
        if (accum_len > 0) {
            if (accum_len + (int)len + 2 < (int)sizeof(accum)) {
                accum[accum_len++] = '\n';
                memcpy(accum + accum_len, line, len);
                accum_len += (int)len;
                accum[accum_len] = '\0';
            }
        } else {
            memcpy(accum, line, len + 1);
            accum_len = (int)len;
        }

        /* Check if we need more input: count unmatched braces/parens/brackets.
         * Delimiters inside string literals (e.g. "hello {world}") are
         * ignored so they don't interfere with multi-line detection. */
        int depth = 0;
        bool in_string = false;
        for (int i = 0; i < accum_len; i++) {
            char ch = accum[i];
            if (ch == '"' && (i == 0 || accum[i - 1] != '\\')) {
                in_string = !in_string;
                continue;
            }
            if (in_string) continue;
            if (ch == '{' || ch == '(' || ch == '[') depth++;
            else if (ch == '}' || ch == ')' || ch == ']') depth--;
        }
        bool ends_semicolon = (accum_len > 0 && accum[accum_len - 1] == ';');
        bool ends_brace    = (accum_len > 0 && accum[accum_len - 1] == '}');

        if (depth > 0) continue; /* need more closing delimiters */
        if (depth < 0) {
            /* mismatched, execute anyway */
            vm_execute_string(vm, accum, "<repl>");
            accum_len = 0;
            continue;
        }

        /* Depth == 0: input is balanced.  If it ends with ; or } it
         * is a complete statement/block — execute immediately.  Otherwise,
         * in TTY mode, check whether the input starts with a keyword that
         * introduces a block (def, if, etc.) and wait for more input. */
#ifdef _WIN32
        int is_tty = _isatty(_fileno(stdin));
#else
        int is_tty = isatty(fileno(stdin));
#endif
        if (is_tty && !ends_semicolon && !ends_brace && accum_len > 0 && accum[0] != '\0') {
            bool starts_keyword = false;
            const char* keywords[] = {"def", "if", "while", "for", "var", "try", NULL};
            for (int k = 0; keywords[k]; k++) {
                size_t kwlen = strlen(keywords[k]);
                if ((size_t)accum_len > kwlen && memcmp(accum, keywords[k], kwlen) == 0 &&
                    (accum[kwlen] == ' ' || accum[kwlen] == '(')) {
                    starts_keyword = true; break;
                }
            }
            if (starts_keyword) continue; /* needs more input */
        } else if (!is_tty) {
            /* Non-interactive: execute every complete input immediately */
        }

        /* Execute accumulated input */
        vm_execute_string(vm, accum, "<repl>");
        accum_len = 0;
    }
}

/* ================================================================
 * File helpers
 * ================================================================ */

/** Read a file into a PHMAS-allocated buffer. Caller must phmas_free it. */
static char* read_file_phmas(phmas_t* heap, const char* path, size_t* out_len) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "Error: cannot open file '%s'\n", path);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz < 0) {
        fclose(f);
        fprintf(stderr, "Error: cannot determine file size '%s'\n", path);
        return NULL;
    }
    fseek(f, 0, SEEK_SET);
    char* buf = (char*)phmas_malloc(heap, (size_t)sz + 1);
    if (!buf) {
        fclose(f);
        fprintf(stderr, "Error: out of memory reading '%s'\n", path);
        return NULL;
    }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[n] = '\0';
    if (out_len) *out_len = n;
    return buf;
}

static const char* file_ext(const char* path) {
    const char* dot = strrchr(path, '.');
    return dot ? dot : "";
}

/* ================================================================
 * Entry point
 * ================================================================ */

int main(int argc, char** argv) {
    const char* prog = argv[0];
    const char* input_file = NULL;
    const char* output_file = NULL;
    const char* eval_expr = NULL;
    bool compile_only = false;
    bool run_bytecode = false;
    size_t pool_size_mb = 64;
    double gc_threshold = 0.75;
    bool enable_debug = false;

    /* Parse arguments */
    int i = 1;
    while (i < argc) {
        const char* arg = argv[i];

        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            print_help(prog);
            return 0;
        }
        if (strcmp(arg, "-v") == 0 || strcmp(arg, "--version") == 0) {
            printf("%s v%s\n", PDS_NAME, PDS_VERSION);
            return 0;
        }
        if (strcmp(arg, "-c") == 0) {
            compile_only = true;
            i++;
            if (i < argc) {
                input_file = argv[i];
            } else {
                fprintf(stderr, "Error: -c requires a source file\n");
                return 1;
            }
            i++;
            continue;
        }
        if (strcmp(arg, "-r") == 0) {
            run_bytecode = true;
            i++;
            if (i < argc) {
                input_file = argv[i];
            } else {
                fprintf(stderr, "Error: -r requires a .pdc file\n");
                return 1;
            }
            i++;
            continue;
        }
        if (strcmp(arg, "-e") == 0) {
            i++;
            if (i < argc) {
                eval_expr = argv[i];
            } else {
                fprintf(stderr, "Error: -e requires an expression\n");
                return 1;
            }
            i++;
            continue;
        }
        if (strcmp(arg, "-o") == 0) {
            i++;
            if (i < argc) {
                output_file = argv[i];
            } else {
                fprintf(stderr, "Error: -o requires an output file path\n");
                return 1;
            }
            i++;
            continue;
        }
        if (strcmp(arg, "--pool-size") == 0) {
            i++;
            if (i >= argc) {
                fprintf(stderr, "Error: --pool-size requires a value (MB)\n");
                return 1;
            }
            long val = atol(argv[i]);
            if (val <= 0 || val > 65536) {
                fprintf(stderr, "Error: --pool-size must be 1–65536 MB\n");
                return 1;
            }
            pool_size_mb = (size_t)val;
            i++;
            continue;
        }
        if (strcmp(arg, "--gc-threshold") == 0) {
            i++;
            if (i >= argc) {
                fprintf(stderr, "Error: --gc-threshold requires a value\n");
                return 1;
            }
            gc_threshold = atof(argv[i]);
            if (gc_threshold <= 0.0 || gc_threshold > 1.0) {
                fprintf(stderr, "Error: --gc-threshold must be 0.0–1.0\n");
                return 1;
            }
            i++;
            continue;
        }
        if (strcmp(arg, "--debug") == 0) {
            enable_debug = true;
            i++;
            continue;
        }

        /* Positional argument: assume it's a file */
        if (arg[0] != '-') {
            if (!input_file) {
                input_file = arg;
            } else if (!output_file) {
                output_file = arg;
            }
            i++;
            continue;
        }

        fprintf(stderr, "Unknown option: %s\nTry '%s --help'\n", arg, prog);
        return 1;
    }

    /* Create memory pool */
    size_t pool_size = pool_size_mb * 1024 * 1024;
    void* pool = POOL_ALLOC(pool_size);
    if (!pool) {
        fprintf(stderr, "Error: cannot allocate %zu MB memory pool\n", pool_size_mb);
        return 1;
    }

    /* Configure and create VM */
    VM_Config config = {
        .heap_size          = pool_size,
        .thread_stack_size  = 128 * 1024,
        .nursery_size       = 0,
        .gc_threshold       = gc_threshold,
        .safepoint_interval = 200,
        .enable_debug       = enable_debug,
    };
    VM_Instance* vm = vm_create_with_config(pool, pool_size, &config);
    if (!vm) {
        fprintf(stderr, "Error: cannot create VM instance\n");
        POOL_FREE(pool, pool_size);
        return 1;
    }

    int exit_code = 0;

    /* Mode dispatch */
    if (eval_expr) {
        /* -e: evaluate expression */
        exit_code = vm_execute_string(vm, eval_expr, "<eval>");

    } else if (compile_only && input_file) {
        /* -c: compile to bytecode */
        phmas_t* heap = (phmas_t*)vm->allocator.ctx;
        size_t src_len = 0;
        char* source = read_file_phmas(heap, input_file, &src_len);
        if (!source) {
            exit_code = 1;
            goto cleanup;
        }

        Compiler c;
        compiler_init(&c, vm, source, input_file);
        FuncProto* proto = compiler_compile(&c);

        if (c.had_error || !proto) {
            fprintf(stderr, "Compilation failed\n");
            if (proto) funcproto_free(proto);
            phmas_free(heap, source);
            exit_code = 1;
            goto cleanup;
        }

        /* Determine output path (use static buffer to avoid dangling ptr) */
        {
            static char def_out[1024];
            if (!output_file) {
                size_t flen = strlen(input_file);
                if (flen > 4 && strcmp(file_ext(input_file), ".pds") == 0) {
                    snprintf(def_out, sizeof(def_out), "%.*s.pdc",
                             (int)(flen - 4), input_file);
                } else {
                    snprintf(def_out, sizeof(def_out), "%s.pdc", input_file);
                }
                output_file = def_out;
            }

            if (vm_dump_bytecode(vm, proto, output_file) == 0) {
                printf("Compiled: %s -> %s (%u instructions, %u constants)\n",
                       input_file, output_file,
                       proto->code_count, proto->const_count);
            } else {
                fprintf(stderr, "Error: failed to write bytecode to '%s'\n", output_file);
                exit_code = 1;
            }
        }

        funcproto_free(proto);
        phmas_free(heap, source);

    } else if (run_bytecode && input_file) {
        /* -r: load compiled bytecode and execute it */
        FuncProto* proto = vm_load_bytecode(vm, input_file);
        if (!proto) {
            fprintf(stderr, "Error: cannot load bytecode from '%s'\n", input_file);
            exit_code = 1;
            goto cleanup;
        }
        printf("Loaded: %s (%u instructions, %u constants, arity=%u)\n",
               input_file, proto->code_count, proto->const_count, proto->arity);
        exit_code = vm_execute_proto(vm, proto);

    } else if (input_file) {
        /* Execute a file (.pds or .pdc) */
        exit_code = vm_execute_file(vm, input_file);

    } else {
        /* No input: start REPL */
        repl_run(vm);
    }

cleanup:
    vm_destroy(vm);
    POOL_FREE(pool, pool_size);
    return exit_code;
}
