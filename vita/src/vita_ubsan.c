/* Diagnostics for code built with -fsanitize=shift-exponent (recoverable):
 * GCC calls this handler before a shift whose count is negative or not
 * smaller than the operand's width. The PS1's MIPS (and the x86 of
 * RE:INTEGRAL's PC build) mask the count to 5 bits, the Vita's ARM uses its
 * low byte, so such a shift can give another result here. Each site is
 * logged once, then the shift runs as compiled. Only linked in when the game
 * code is built with the sanitizer (see CMakeLists.txt). */

#include <stdint.h>
#include <stdio.h>

typedef struct {
    const char* file;
    unsigned line;
    unsigned column;
} UbsanLocation;

typedef struct {
    UbsanLocation location;
    const void* lhs_type;
    const void* rhs_type;
} UbsanShiftData;

#define MAX_SITES 512

static void Report(const UbsanShiftData* data, uintptr_t lhs, uintptr_t rhs) {
    static const void* seen[MAX_SITES];
    static int count;
    for (int i = 0; i < count; ++i) {
        if (seen[i] == data) {
            return;
        }
    }
    if (count < MAX_SITES) {
        seen[count++] = data;
    }
    printf("[ubsan] shift count out of range at %s:%u:%u (value 0x%lx, count %ld)\n",
           data->location.file, data->location.line, data->location.column,
           (unsigned long)lhs, (long)rhs);
}

void __ubsan_handle_shift_out_of_bounds(const UbsanShiftData* data, uintptr_t lhs,
                                        uintptr_t rhs) {
    Report(data, lhs, rhs);
}

void __ubsan_handle_shift_out_of_bounds_abort(const UbsanShiftData* data, uintptr_t lhs,
                                              uintptr_t rhs) {
    Report(data, lhs, rhs);
}
