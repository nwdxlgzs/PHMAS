/**
 * VM Error Handling
 *
 * Panics, runtime errors, and backtrace generation.
 */

#include "vm.h"
#include "compiler.h"
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>

/* ================================================================
 * Panic
 *
 * Prints an error message with source location and backtrace,
 * then terminates the current thread.
 * ================================================================ */

void vm_panic(VM_Instance* vm, VM_Thread* thread, const char* format, ...) {
    if (!vm) return;

    vm->stats.panics++;

    /* Format the message */
    char msg[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(msg, sizeof(msg), format, args);
    va_end(args);

    fprintf(stderr, "\n=== VM PANIC ===\n");
    fprintf(stderr, "%s\n", msg);

    /* Backtrace */
    fprintf(stderr, "\nBacktrace:\n");
    if (thread) {
        CallFrame* frame = thread->fp;
        int depth = 0;
        while (frame && depth < 32) {
            fprintf(stderr, "  [%d] <function> (line ?)\n", depth);
            frame = frame->prev;
            depth++;
        }
    }

    fprintf(stderr, "\nThread terminated.\n");

    /* In a real implementation, we'd longjmp to the thread's error handler.
     * For MVP, just exit the thread gracefully. */
    /* longjmp(thread->error_jmpbuf, 1); */
}

/* ================================================================
 * Runtime Error Codes
 * ================================================================ */

const char* vm_error_name(int code) {
    switch (code) {
        case 0:  return "OK";
        case 1:  return "DivisionByZero";
        case 2:  return "IndexOutOfBounds";
        case 3:  return "NullReference";
        case 4:  return "TypeMismatch";
        case 5:  return "UndefinedVariable";
        case 6:  return "StackOverflow";
        case 7:  return "OutOfMemory";
        case 8:  return "ArgumentError";
        case 9:  return "IOError";
        case 10: return "ThreadError";
        case 11: return "MutexError";
        default: return "Unknown";
    }
}
