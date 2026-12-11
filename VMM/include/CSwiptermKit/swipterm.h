#ifndef SWIPTERM_H
#define SWIPTERM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct swipterm_runtime swipterm_runtime;
typedef struct swipterm_process swipterm_process;
typedef struct swipterm_terminal swipterm_terminal;
typedef struct swipterm_invocation swipterm_invocation;
typedef struct swipterm_network swipterm_network;
struct swipterm_kernel;

typedef struct swipterm_root_builder swipterm_root_builder;
typedef struct swipterm_archive swipterm_archive;

typedef bool (*swipterm_progress_handler)(void *context, double fraction);

typedef struct {
    void *context;
    swipterm_progress_handler progress;
    void (*metadata)(void *context, const char *name, const void *data, size_t size);
    void (*entry)(void *context, const char *path, uint32_t mode, const uint8_t *sha1);
} swipterm_package_callbacks;

swipterm_root_builder *swipterm_root_builder_create(const char *root_path, uint64_t disk_size, char **error_message);
bool swipterm_root_builder_add_file(swipterm_root_builder *builder, const char *archive_path, void *context,
                                    swipterm_progress_handler progress, char **error_message);
bool swipterm_root_builder_add_layer(swipterm_root_builder *builder, const char *archive_path, uint64_t offset,
                                     uint64_t length, void *context, swipterm_progress_handler progress,
                                     char **error_message);
bool swipterm_root_builder_add_package(swipterm_root_builder *builder, const char *package_path,
                                       const swipterm_package_callbacks *callbacks, char **error_message);
int swipterm_root_builder_read(swipterm_root_builder *builder, const char *path, void **data_out, size_t *size_out);
int swipterm_root_builder_write(swipterm_root_builder *builder, const char *path, const void *data, size_t size,
                                uint32_t mode);
int swipterm_root_builder_write_file(swipterm_root_builder *builder, const char *path, int fd, uint32_t mode);
int swipterm_root_builder_symlink(swipterm_root_builder *builder, const char *path, const char *target);
int swipterm_root_builder_list(swipterm_root_builder *builder, const char *path, char ***names_out, size_t *count_out);
bool swipterm_root_builder_finish(swipterm_root_builder *builder, char **error_message);
void swipterm_root_builder_free(swipterm_root_builder *builder);

int swipterm_root_builder_remove(swipterm_root_builder *builder, const char *path);

typedef struct {
    const char *path;
    const void *data;
    size_t size;
} swipterm_export_file;

bool swipterm_root_export(const char *root_path, const char *archive_path, const swipterm_export_file *files,
                          size_t file_count, void *context, swipterm_progress_handler progress, char **error_message);

typedef struct {
    const char *name;
    uint32_t mode;
    int64_t size;
    const char *symlink;
    const char *hardlink;
    int64_t data_offset;
} swipterm_archive_entry;

swipterm_archive *swipterm_archive_open(const char *path, bool decompress, char **error_message);
int swipterm_archive_next(swipterm_archive *archive, swipterm_archive_entry *entry_out, char **error_message);
ssize_t swipterm_archive_read(swipterm_archive *archive, void *buffer, size_t length, char **error_message);
void swipterm_archive_close(swipterm_archive *archive);

typedef enum {
    SWIPTERM_HALT_NONE = 0,
    SWIPTERM_HALT_EXIT = 1,
    SWIPTERM_HALT_REBOOT = 2,
    SWIPTERM_HALT_POWER_OFF = 3,
} swipterm_halt_reason;

typedef struct {
    const char *mime;
    const void *data;
    size_t length;
} swipterm_clipboard_item;

typedef struct {
    void *context;
    void (*console_output)(void *context, const void *data, size_t length);
    void (*halt)(void *context, swipterm_halt_reason reason, int wait_status);
    void (*ready)(void *context, int status);
    void (*process_exit)(void *context, int status);
    void *(*command_start)(void *context, swipterm_invocation *invocation,
                           size_t argc, const char *const *argv, const char *const *envp,
                           const char *working_directory, int input_fd, int output_fd, int error_fd);
    void (*command_abort)(void *context);
    void (*command_resize)(void *context, unsigned short columns, unsigned short rows);
    void (*command_release)(void *context);
    void *(*device_open)(void *context, int flags, int *error_out);
    ssize_t (*device_read)(void *file, void *buffer, size_t length);
    ssize_t (*device_write)(void *file, const void *buffer, size_t length);
    void (*device_close)(void *file);
    int (*clipboard_read)(void *context, const char *mime, void **data_out, size_t *length_out);
    void (*clipboard_write)(void *context, size_t count, const swipterm_clipboard_item *items);
} swipterm_callbacks;

typedef enum {
    SWIPTERM_KERNEL_INSTALLED = 0,
    SWIPTERM_KERNEL_RELEASE = 1,
    SWIPTERM_KERNEL_NATIVE = 2,
} swipterm_kernel_selection;

typedef struct {
    const char *root_path;
    const char *hostname;
    swipterm_callbacks callbacks;
    swipterm_kernel_selection kernel;
    const char *kernel_release;
    const struct swipterm_kernel *native_kernel;
    swipterm_network *network;
} swipterm_options;

bool swipterm_jit_is_prepared(void);
bool swipterm_jit_is_enabled(void);
void swipterm_jit_set_enabled(bool enabled);
bool swipterm_jit_prepare(char **error_message);

/* Ahead-of-time translated blocks linked into the image. They need no executable memory. */
bool swipterm_aot_is_enabled(void);
void swipterm_aot_set_enabled(bool enabled);
/* 0: no table linked, 1: in use, 2: made by a different emitter and ignored. */
int swipterm_aot_table_state(void);
void swipterm_aot_get_stats(uint64_t *table_pages, uint64_t *table_blocks, uint64_t *decoded_pages,
                            uint64_t *bound_pages, uint64_t *bound_blocks, uint64_t *jit_blocks);
/* Pages with no exact match in the table that bound blocks by content (family match), and those blocks. */
void swipterm_aot_get_family_stats(uint64_t *pages, uint64_t *blocks);

typedef struct swipterm_aot_gen_stats {
    uint64_t pages_recorded;
    uint64_t blocks_recorded;
    uint64_t pages_emitted;
    uint64_t blocks_emitted;
    uint64_t blocks_skipped;
    uint64_t code_bytes;
    uint64_t family_blocks;
} swipterm_aot_gen_stats_t;

/* Offline: turn recorded JIT pages and blocks into assembler inputs for cpu_fast_arm64.S. */
int swipterm_aot_generate(const char *const *record_paths, size_t record_count, const char *out_dir,
                          swipterm_aot_gen_stats_t *stats);

int swipterm_root_kernels(const char *root_path, char ***releases_out, size_t *count_out);
void swipterm_free_strings(char **strings, size_t count);
int swipterm_root_read(const char *root_path, const char *path, void **data_out, size_t *size_out);

int swipterm_boot(const swipterm_options *options, swipterm_runtime **runtime_out, char **error_message);
void swipterm_begin_shutdown(swipterm_runtime *runtime);
void swipterm_shutdown(swipterm_runtime *runtime);
int swipterm_start_init(swipterm_runtime *runtime, const char *path,
                        size_t argc, const char *const *argv, const char *const *envp);
void swipterm_suspend(swipterm_runtime *runtime);
void swipterm_resume(swipterm_runtime *runtime);
void swipterm_reclaim_memory(swipterm_runtime *runtime);

typedef enum {
    SWIPTERM_STDIO_NULL = 0,
    SWIPTERM_STDIO_TERMINAL = 1,
    SWIPTERM_STDIO_PIPE = 2,
} swipterm_stdio_kind;

typedef struct {
    swipterm_stdio_kind kind;
    swipterm_terminal *terminal;
} swipterm_stdio;

typedef struct {
    const char *path;
    size_t argc;
    const char *const *argv;
    const char *const *envp;
    const char *working_directory;
    swipterm_stdio stdio[3];
    void *context;
    uint32_t disk;
    const char *hostname;
    bool shell;
    swipterm_invocation *stdio_invocation;
} swipterm_spawn_options;

int swipterm_spawn(swipterm_runtime *runtime, const swipterm_spawn_options *options,
                   swipterm_process **process_out, int *input_fd_out);
int swipterm_spawn_with_pipes(swipterm_runtime *runtime, const swipterm_spawn_options *options,
                              swipterm_process **process_out, int *input_fd_out, int *output_fd_out,
                              int *error_fd_out);

typedef struct {
    swipterm_terminal *terminal;
    const char *user;
    const char *working_directory;
    const char *command;
    const char *const *envp;
    void *context;
} swipterm_login_options;

int swipterm_login(swipterm_runtime *runtime, const swipterm_login_options *options,
                   swipterm_process **process_out);
int swipterm_process_signal(swipterm_process *process, int signal);
void swipterm_process_release(swipterm_process *process);

swipterm_terminal *swipterm_terminal_create(swipterm_runtime *runtime,
                                            unsigned short columns, unsigned short rows, int *error_out);
int swipterm_terminal_notify_fd(swipterm_terminal *terminal);
ssize_t swipterm_terminal_read(swipterm_terminal *terminal, void *buffer, size_t length);
int swipterm_terminal_write(swipterm_terminal *terminal, const void *data, size_t length);
void swipterm_terminal_resize(swipterm_terminal *terminal, unsigned short columns, unsigned short rows);
void swipterm_terminal_close(swipterm_terminal *terminal);
void swipterm_terminal_release(swipterm_terminal *terminal);

int swipterm_stat_path(swipterm_runtime *runtime, const char *path, uint32_t *mode_out);
int swipterm_read_file(swipterm_runtime *runtime, const char *path, void **data_out, size_t *length_out);
int swipterm_write_file(swipterm_runtime *runtime, const char *path,
                        const void *data, size_t length, uint32_t mode);
int swipterm_create_directory(swipterm_runtime *runtime, const char *path, uint32_t mode, bool intermediates);
int swipterm_remove_file(swipterm_runtime *runtime, const char *path);
int swipterm_mount(swipterm_runtime *runtime, const char *host_path, const char *guest_path, bool read_only);
int swipterm_unmount(swipterm_runtime *runtime, const char *guest_path);

int swipterm_disk_attach(swipterm_runtime *runtime, const char *root_path, bool read_only, uint32_t *disk_out);
int swipterm_disk_detach(swipterm_runtime *runtime, uint32_t disk);
int swipterm_disk_mount(swipterm_runtime *runtime, uint32_t disk, const char *guest_path);
int swipterm_disk_unmount(swipterm_runtime *runtime, uint32_t disk, const char *guest_path);

int swipterm_register_command(swipterm_runtime *runtime, const char *name, void *context);
int swipterm_invocation_raw_tty(swipterm_invocation *invocation, unsigned short *columns_out, unsigned short *rows_out);
void swipterm_invocation_finish(swipterm_invocation *invocation, int status);
void swipterm_invocation_release(swipterm_invocation *invocation);

int swipterm_register_device(swipterm_runtime *runtime, const char *path, void *context);
int swipterm_set_clipboard_offers(swipterm_runtime *runtime, size_t count, const char *const *mimes);

typedef void (*swipterm_usage_handler)(void *context, size_t count, const char *const *names,
                                       const uint64_t *energy_nanojoules, const uint64_t *cpu_microseconds);
int swipterm_collect_usage(swipterm_runtime *runtime, uint64_t min_vcpu_ns, void *context,
                           swipterm_usage_handler handler);

#endif
