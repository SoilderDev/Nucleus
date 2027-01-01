#include <nucleus/stdio.h>
#include <nucleus/string.h>
#include <nucleus/time/timer.h>
#include <nucleus/util/spinlock.h>

#define LOG_SIZE  (1U << 17)
#define LINE_SIZE 1024
#define ALIGN8(size) (((size) + 7) & ~7ULL)

static const char *log_prefix[LOG_LEVEL_COUNT] = {
    [LOG_EMERG]  = "EMERG ",
    [LOG_ALERT]  = "ALERT ",
    [LOG_CRIT]   = "CRIT  ",
    [LOG_ERR]    = "ERROR ",
    [LOG_WARN]   = "WARN  ",
    [LOG_NOTICE] = "NOTICE",
    [LOG_INFO]   = "INFO  ",
    [LOG_DEBUG]  = "DEBUG "
};

static enum log_level max_level = LOG_DEBUG;        // of the debug port
static enum log_level console_level = LOG_DEBUG;    // of the consoles
bool panic_in_progress = false;
void (*log_console_write)(const struct log_record* record, cstr text, usize length) = NULL;

// Records follow each other in a ring, each with its text behind it. Positions
// only grow.
static u8 ring[LOG_SIZE] __attribute__((aligned(8)));
static spinlock_t ring_lock = SPINLOCK_INIT;
static u64 first_pos = 0, next_pos = 0;
static u64 first_seq = 0, next_seq = 0;

static u64 lock_ring(void) {
    if (panic_in_progress)
        lock_release(&ring_lock);

    return lock_acquire_irqsave(&ring_lock);
}

static void copy_in(u64 pos, const void* data, usize size) {
    for (usize i = 0; i < size; i++)
        ring[(pos + i) % LOG_SIZE] = ((const u8*)data)[i];
}

static void copy_out(u64 pos, void* data, usize size) {
    for (usize i = 0; i < size; i++)
        ((u8*)data)[i] = ring[(pos + i) % LOG_SIZE];
}

static u64 record_size(const struct log_record* record) {
    return ALIGN8(sizeof(*record) + record->length);
}

static struct log_record store(enum log_level level, u32 facility, cstr text, usize length) {
    if (length > LINE_SIZE)
        length = LINE_SIZE;

    u64 flags = lock_ring();
    struct log_record record = { next_seq++, timer_ticks() * NSEC_PER_TICK, length, level, facility };

    while (next_pos + record_size(&record) - first_pos > LOG_SIZE) {
        struct log_record old;

        copy_out(first_pos, &old, sizeof(old));
        first_pos += record_size(&old);
        first_seq++;
    }

    copy_in(next_pos, &record, sizeof(record));
    copy_in(next_pos + sizeof(record), text, length);
    next_pos += record_size(&record);
    lock_release_irqrestore(&ring_lock, flags);

    return record;
}

bool log_read(u64* seq, struct log_record* record, char* text, usize size) {
    u64 flags = lock_ring();
    u64 pos = first_pos;
    bool found = false;

    while (pos != next_pos && !found) {
        copy_out(pos, record, sizeof(*record));
        found = record->seq >= *seq;

        if (!found)
            pos += record_size(record);
    }

    if (found) {
        if (record->length > size)
            record->length = size;

        copy_out(pos + sizeof(*record), text, record->length);
        *seq = record->seq + 1;
    }

    lock_release_irqrestore(&ring_lock, flags);

    return found;
}

u64 log_first_seq(void) {
    return __atomic_load_n(&first_seq, __ATOMIC_ACQUIRE);
}

u64 log_next_seq(void) {
    return __atomic_load_n(&next_seq, __ATOMIC_ACQUIRE);
}

void log_set_level(enum log_level level) {
    if (level >= LOG_LEVEL_COUNT) return;

    __atomic_store_n(&max_level, level, __ATOMIC_RELAXED);
    log_set_console_level(level);
}

enum log_level log_get_console_level(void) {
    return __atomic_load_n(&console_level, __ATOMIC_RELAXED);
}

void log_set_console_level(enum log_level level) {
    if (level < LOG_LEVEL_COUNT)
        __atomic_store_n(&console_level, level, __ATOMIC_RELAXED);
}

void log_add(enum log_level level, u32 facility, cstr text, usize length) {
    while (length && text[length - 1] == '\n')
        length--;

    struct log_record record = store(level, facility, text, length);

    if (level <= __atomic_load_n(&max_level, __ATOMIC_RELAXED)) {
        u64 ms = record.time / NSEC_PER_TICK;
        char line[LINE_SIZE + 64];
        int size = snprintf(line, sizeof(line), "[%9llu.%06llu] <%s> %.*s\n", ms / 1000, ms % 1000 * 1000,
                            log_prefix[level], (int)record.length, text);

        debug_write(line, size);
    }

    if (log_console_write && level <= log_get_console_level())
        log_console_write(&record, text, record.length);
}

void printk(enum log_level level, cstr fmt, ...) {
    char text[LINE_SIZE];
    va_list args;

    va_start(args, fmt);
    int length = kvprintf(text, sizeof(text), fmt, args);
    va_end(args);

    if (length > (int)sizeof(text) - 1)
        length = sizeof(text) - 1;

    log_add(level, 0, text, length);
}
