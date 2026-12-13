#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "file_system.h"
#include "runtime.h"
#include "../../../src/modules/file_system/internal/file_system_internal.h"
#include "../../../src/modules/file_system/internal/game_pak.h"

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

enum {
    PAK_ALL_SHARING = FILE_SYSTEM_SHARE_READ | FILE_SYSTEM_SHARE_WRITE | FILE_SYSTEM_SHARE_DELETE,
    PAK_READ_WRITE = FILE_SYSTEM_READ_DATA | FILE_SYSTEM_WRITE_DATA,
    PAK_THREAD_COUNT = 4,
    PAK_THREAD_ITERATIONS = 64
};

typedef struct PakBuilderEntry {
    uint32_t parent_index;
    uint32_t first_child;
    uint32_t child_count;
    char *name;
    char *key;
    uint32_t kind;
    const unsigned char *data;
    uint64_t size;
    uint64_t data_offset;
    uint32_t name_offset;
    uint32_t key_offset;
    uint64_t hash;
} PakBuilderEntry;

static void write_u32_le(unsigned char *out, uint32_t value)
{
    out[0] = (unsigned char)(value & 0xffu);
    out[1] = (unsigned char)((value >> 8) & 0xffu);
    out[2] = (unsigned char)((value >> 16) & 0xffu);
    out[3] = (unsigned char)((value >> 24) & 0xffu);
}

static void write_u64_le(unsigned char *out, uint64_t value)
{
    write_u32_le(out, (uint32_t)(value & 0xffffffffu));
    write_u32_le(out + 4, (uint32_t)(value >> 32));
}

static void encode_header(unsigned char *out, const GamePakHeader *header)
{
    memcpy(out, header->magic, 8);
    write_u32_le(out + 8, header->version);
    write_u32_le(out + 12, header->flags);
    write_u32_le(out + 16, header->block_size);
    write_u32_le(out + 20, header->entry_count);
    write_u32_le(out + 24, header->string_table_size);
    write_u32_le(out + 28, header->hash_bucket_count);
    write_u64_le(out + 32, header->index_offset);
    write_u64_le(out + 40, header->index_size);
    write_u64_le(out + 48, header->data_offset);
    write_u32_le(out + 56, header->index_crc32);
    write_u32_le(out + 60, header->reserved);
}

static void encode_entry(unsigned char *out, const GamePakEntry *entry)
{
    write_u32_le(out + 0, entry->parent_index);
    write_u32_le(out + 4, entry->first_child);
    write_u32_le(out + 8, entry->child_count);
    write_u32_le(out + 12, entry->name_offset);
    write_u32_le(out + 16, entry->name_length);
    write_u32_le(out + 20, entry->key_offset);
    write_u32_le(out + 24, entry->key_length);
    write_u32_le(out + 28, entry->kind);
    write_u32_le(out + 32, entry->compression);
    write_u32_le(out + 36, entry->reserved);
    write_u64_le(out + 40, entry->data_offset);
    write_u64_le(out + 48, entry->logical_size);
    write_u64_le(out + 56, entry->hash);
}

static void write_test_pak(const char *path, PakBuilderEntry *entries, uint32_t entry_count)
{
    size_t string_cap = 1024;
    char *strings = malloc(string_cap);
    CHECK(strings);
    uint32_t string_size = 0;

    for (uint32_t i = 0; i < entry_count; ++i) {
        size_t name_len = strlen(entries[i].name);
        size_t key_len = strlen(entries[i].key);
        while (string_size + name_len + key_len + 2 > string_cap) {
            string_cap *= 2;
            strings = realloc(strings, string_cap);
            CHECK(strings);
        }
        entries[i].name_offset = string_size;
        memcpy(strings + string_size, entries[i].name, name_len + 1);
        string_size += (uint32_t)(name_len + 1);

        entries[i].key_offset = string_size;
        memcpy(strings + string_size, entries[i].key, key_len + 1);
        string_size += (uint32_t)(key_len + 1);

        entries[i].hash = game_pak_fnv1a64(entries[i].key, key_len);
    }

    uint32_t bucket_count = 16;
    while (bucket_count <= entry_count * 2)
        bucket_count *= 2;
    uint32_t *buckets = malloc(bucket_count * sizeof(*buckets));
    CHECK(buckets);
    for (uint32_t i = 0; i < bucket_count; ++i)
        buckets[i] = GAME_PAK_EMPTY_BUCKET;
    for (uint32_t i = 0; i < entry_count; ++i) {
        uint32_t slot = (uint32_t)entries[i].hash & (bucket_count - 1);
        while (buckets[slot] != GAME_PAK_EMPTY_BUCKET)
            slot = (slot + 1) & (bucket_count - 1);
        buckets[slot] = i;
    }

    uint64_t index_offset = sizeof(GamePakHeader);
    uint64_t index_size = (uint64_t)entry_count * sizeof(GamePakEntry) +
                          (uint64_t)bucket_count * sizeof(uint32_t) +
                          (uint64_t)string_size;
    uint64_t data_offset = index_offset + index_size;
    uint64_t cursor = data_offset;
    for (uint32_t i = 0; i < entry_count; ++i) {
        if (entries[i].kind == GAME_PAK_ENTRY_FILE) {
            entries[i].data_offset = cursor;
            cursor += entries[i].size;
        }
    }

    unsigned char *index_buf = malloc((size_t)index_size);
    CHECK(index_buf);
    unsigned char *ptr = index_buf;
    for (uint32_t i = 0; i < entry_count; ++i) {
        GamePakEntry raw = {
            .parent_index = entries[i].parent_index,
            .first_child = entries[i].first_child,
            .child_count = entries[i].child_count,
            .name_offset = entries[i].name_offset,
            .name_length = (uint32_t)strlen(entries[i].name),
            .key_offset = entries[i].key_offset,
            .key_length = (uint32_t)strlen(entries[i].key),
            .kind = entries[i].kind,
            .compression = GAME_PAK_COMPRESSION_NONE,
            .reserved = 0,
            .data_offset = entries[i].data_offset,
            .logical_size = entries[i].size,
            .hash = entries[i].hash
        };
        encode_entry(ptr, &raw);
        ptr += sizeof(GamePakEntry);
    }
    for (uint32_t i = 0; i < bucket_count; ++i) {
        write_u32_le(ptr, buckets[i]);
        ptr += sizeof(uint32_t);
    }
    memcpy(ptr, strings, string_size);

    GamePakHeader header = {
        .magic = {'C', 'R', 'F', 'P', 'K', '0', '0', '1'},
        .version = GAME_PAK_VERSION,
        .flags = 0,
        .block_size = GAME_PAK_DEFAULT_BLOCK_SIZE,
        .entry_count = entry_count,
        .string_table_size = string_size,
        .hash_bucket_count = bucket_count,
        .index_offset = index_offset,
        .index_size = index_size,
        .data_offset = data_offset,
        .index_crc32 = game_pak_crc32(index_buf, (size_t)index_size),
        .reserved = 0
    };
    unsigned char header_buf[sizeof(GamePakHeader)];
    encode_header(header_buf, &header);

    FILE *fp = fopen(path, "wb");
    CHECK(fp);
    CHECK(fwrite(header_buf, 1, sizeof(header_buf), fp) == sizeof(header_buf));
    CHECK(fwrite(index_buf, 1, (size_t)index_size, fp) == (size_t)index_size);
    for (uint32_t i = 0; i < entry_count; ++i) {
        if (entries[i].kind == GAME_PAK_ENTRY_FILE && entries[i].size > 0)
            CHECK(fwrite(entries[i].data, 1, (size_t)entries[i].size, fp) == (size_t)entries[i].size);
    }
    CHECK(!fclose(fp));

    free(index_buf);
    free(buckets);
    free(strings);
}

static FileSystemReply pak_exec(RuntimeContext *runtime, FileSystemOperation op,
                                FileSystemRequest req, FileSystemStatus expected)
{
    FileSystemIoResult immediate = {FILE_SYSTEM_UNSUCCESSFUL, UINT64_MAX};
    req.immediate_result = &immediate;
    FileSystemReply reply;
    FileSystemStatus status = file_system_execute(runtime, NULL, op, &req, &reply);
    if (status != expected)
        fprintf(stderr, "pak op %#x got %#x expected %#x\n", (unsigned)op, status, expected);
    CHECK(status == expected);
    return reply;
}

static ServerHandle pak_open(RuntimeContext *runtime, const char *path, uint32_t access,
                             uint32_t options, FileSystemDisposition disp, FileSystemStatus expected)
{
    FileSystemRequest req = {.arguments.open = {path, access, PAK_ALL_SHARING, options, disp}};
    FileSystemReply reply = pak_exec(runtime, FILE_SYSTEM_OP_OPEN, req, expected);
    return reply.value.handle;
}

static void pak_close(RuntimeContext *runtime, ServerHandle handle)
{
    pak_exec(runtime, FILE_SYSTEM_OP_CLOSE, (FileSystemRequest){.handle = handle}, FILE_SYSTEM_SUCCESS);
}

typedef struct StressArgs {
    const GamePak *pak;
    uint32_t entry_index;
    const unsigned char *expected;
    size_t size;
    unsigned seed;
} StressArgs;

static void *stress_worker(void *arg)
{
    StressArgs *args = arg;
    unsigned char buf[256];
    for (unsigned iter = 0; iter < PAK_THREAD_ITERATIONS; ++iter) {
        size_t off = (args->seed * 17u + iter * 31u) % args->size;
        size_t len = (args->size - off) < sizeof(buf) ? (args->size - off) : sizeof(buf);
        size_t got = 0;
        CHECK(game_pak_read(args->pak, args->entry_index, off, buf, len, &got) == FILE_SYSTEM_SUCCESS);
        CHECK(got == len);
        CHECK(memcmp(buf, args->expected + off, len) == 0);
    }
    return NULL;
}

static void test_pak_negative_cases(const char *dir)
{
    char path[FILE_SYSTEM_PATH_CAPACITY];
    snprintf(path, sizeof(path), "%s/bad_pak.pak", dir);

    const unsigned char payload[] = "abcdef";
    PakBuilderEntry entries[] = {
        {GAME_PAK_NO_PARENT, 1, 1, "", "", GAME_PAK_ENTRY_DIR, NULL, 0, 0, 0, 0, 0},
        {0, 0, 0, "test.bin", "test.bin", GAME_PAK_ENTRY_FILE, payload, sizeof(payload) - 1, 0, 0, 0, 0}
    };
    write_test_pak(path, entries, 2);

    FILE *fp = fopen(path, "r+b");
    CHECK(fp);
    CHECK(fseek(fp, 0, SEEK_SET) == 0 && fputc('X', fp) == 'X');
    CHECK(!fclose(fp));
    GamePak *pak = NULL;
    CHECK(game_pak_open(path, "", &pak) == RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(pak == NULL);

    write_test_pak(path, entries, 2);
    fp = fopen(path, "r+b");
    CHECK(fp);
    CHECK(fseek(fp, 56, SEEK_SET) == 0 && fputc(0xff, fp) == 0xff);
    CHECK(!fclose(fp));
    CHECK(game_pak_open(path, "", &pak) == RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(pak == NULL);

    write_test_pak(path, entries, 2);
    fp = fopen(path, "r+b");
    CHECK(fp);
    unsigned char comp_bytes[4];
    write_u32_le(comp_bytes, 99);
    CHECK(fseek(fp, (long)(sizeof(GamePakHeader) + sizeof(GamePakEntry) + 32), SEEK_SET) == 0);
    CHECK(fwrite(comp_bytes, 1, 4, fp) == 4);
    CHECK(!fclose(fp));
    unsigned char raw_buf[4096];
    fp = fopen(path, "r+b");
    CHECK(fp);
    CHECK(fseek(fp, 0, SEEK_END) == 0);
    long total = ftell(fp);
    CHECK(total > (long)sizeof(GamePakHeader));
    CHECK(fseek(fp, sizeof(GamePakHeader), SEEK_SET) == 0);
    size_t idx_len = (size_t)(total - (long)sizeof(GamePakHeader) - (long)(sizeof(payload) - 1));
    CHECK(idx_len <= sizeof(raw_buf));
    CHECK(fread(raw_buf, 1, idx_len, fp) == idx_len);
    uint32_t new_crc = game_pak_crc32(raw_buf, idx_len);
    unsigned char crc_bytes[4];
    write_u32_le(crc_bytes, new_crc);
    CHECK(fseek(fp, 56, SEEK_SET) == 0);
    CHECK(fwrite(crc_bytes, 1, 4, fp) == 4);
    CHECK(!fclose(fp));
    CHECK(game_pak_open(path, "", &pak) == RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(pak == NULL);

    write_test_pak(path, entries, 2);
    CHECK(truncate(path, 32) == 0);
    CHECK(game_pak_open(path, "", &pak) == RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(pak == NULL);

    write_test_pak(path, entries, 2);
    CHECK(truncate(path, (off_t)(total - 2)) == 0);
    CHECK(game_pak_open(path, "", &pak) == RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(pak == NULL);

    write_test_pak(path, entries, 2);
    fp = fopen(path, "r+b");
    CHECK(fp);
    unsigned char flag_bytes[4];
    write_u32_le(flag_bytes, 1);
    CHECK(fseek(fp, 12, SEEK_SET) == 0 && fwrite(flag_bytes, 1, 4, fp) == 4);
    CHECK(!fclose(fp));
    CHECK(game_pak_open(path, "", &pak) == RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(pak == NULL);

    write_test_pak(path, entries, 2);
    fp = fopen(path, "r+b");
    CHECK(fp);
    unsigned char full_header[sizeof(GamePakHeader)];
    CHECK(fread(full_header, 1, sizeof(full_header), fp) == sizeof(full_header));
    uint32_t bucket_count = (uint32_t)full_header[28] | ((uint32_t)full_header[29] << 8) |
                            ((uint32_t)full_header[30] << 16) | ((uint32_t)full_header[31] << 24);
    uint64_t idx_size_val = (uint64_t)full_header[40] | ((uint64_t)full_header[41] << 8) |
                            ((uint64_t)full_header[42] << 16) | ((uint64_t)full_header[43] << 24);
    CHECK(idx_size_val <= sizeof(raw_buf));
    CHECK(fread(raw_buf, 1, (size_t)idx_size_val, fp) == (size_t)idx_size_val);
    size_t buckets_off = 2 * sizeof(GamePakEntry);
    for (uint32_t slot = 0; slot < bucket_count; ++slot)
        write_u32_le(raw_buf + buckets_off + slot * 4, 0);
    new_crc = game_pak_crc32(raw_buf, (size_t)idx_size_val);
    write_u32_le(crc_bytes, new_crc);
    CHECK(fseek(fp, sizeof(GamePakHeader), SEEK_SET) == 0);
    CHECK(fwrite(raw_buf, 1, (size_t)idx_size_val, fp) == (size_t)idx_size_val);
    CHECK(fseek(fp, 56, SEEK_SET) == 0);
    CHECK(fwrite(crc_bytes, 1, 4, fp) == 4);
    CHECK(!fclose(fp));
    CHECK(game_pak_open(path, "", &pak) == RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(pak == NULL);

    unlink(path);
}

static void test_pak_stress(const char *dir)
{
    char path[FILE_SYSTEM_PATH_CAPACITY];
    snprintf(path, sizeof(path), "%s/stress.pak", dir);
    unsigned char buffers[PAK_THREAD_COUNT][512];
    for (unsigned t = 0; t < PAK_THREAD_COUNT; ++t) {
        for (size_t i = 0; i < sizeof(buffers[t]); ++i)
            buffers[t][i] = (unsigned char)((t * 53u + i * 7u) & 0xffu);
    }
    PakBuilderEntry entries[] = {
        {GAME_PAK_NO_PARENT, 1, 4, "", "", GAME_PAK_ENTRY_DIR, NULL, 0, 0, 0, 0, 0},
        {0, 0, 0, "f0.bin", "f0.bin", GAME_PAK_ENTRY_FILE, buffers[0], sizeof(buffers[0]), 0, 0, 0, 0},
        {0, 0, 0, "f1.bin", "f1.bin", GAME_PAK_ENTRY_FILE, buffers[1], sizeof(buffers[1]), 0, 0, 0, 0},
        {0, 0, 0, "f2.bin", "f2.bin", GAME_PAK_ENTRY_FILE, buffers[2], sizeof(buffers[2]), 0, 0, 0, 0},
        {0, 0, 0, "f3.bin", "f3.bin", GAME_PAK_ENTRY_FILE, buffers[3], sizeof(buffers[3]), 0, 0, 0, 0}
    };
    write_test_pak(path, entries, 5);
    GamePak *pak = NULL;
    CHECK(game_pak_open(path, "", &pak) == RUNTIME_STATUS_OK && pak != NULL);

    pthread_t threads[PAK_THREAD_COUNT];
    StressArgs args[PAK_THREAD_COUNT];
    for (unsigned t = 0; t < PAK_THREAD_COUNT; ++t) {
        args[t] = (StressArgs){
            .pak = pak, .entry_index = t + 1, .expected = buffers[t],
            .size = sizeof(buffers[t]), .seed = t + 1
        };
        CHECK(pthread_create(&threads[t], NULL, stress_worker, &args[t]) == 0);
    }
    for (unsigned t = 0; t < PAK_THREAD_COUNT; ++t)
        CHECK(pthread_join(threads[t], NULL) == 0);
    game_pak_close(pak);
    unlink(path);
}

static void test_pak_positional_and_truncated_reads(const char *dir)
{
    char pak_path[FILE_SYSTEM_PATH_CAPACITY];
    snprintf(pak_path, sizeof(pak_path), "%s/positional.pak", dir);

    unsigned char payload[512];
    for (size_t index = 0; index < sizeof(payload); ++index)
        payload[index] = (unsigned char)((index * 29u + 7u) & 0xffu);

    PakBuilderEntry entries[2] = {
        {.parent_index = GAME_PAK_NO_PARENT, .first_child = 1, .child_count = 1, .name = "", .key = "", .kind = GAME_PAK_ENTRY_DIR},
        {.parent_index = 0, .name = "Payload.bin", .key = "payload.bin", .kind = GAME_PAK_ENTRY_FILE,
         .data = payload, .size = sizeof(payload)}
    };
    write_test_pak(pak_path, entries, 2);

    GamePak *pak = NULL;
    CHECK(game_pak_open(pak_path, "", &pak) == RUNTIME_STATUS_OK && pak);
    uint32_t entry_index = 0;
    CHECK(game_pak_lookup(pak, "payload.bin", &entry_index));

    unsigned char read_buffer[sizeof(payload)];
    size_t bytes_read = 0;
    CHECK(game_pak_read(pak, entry_index, 300, read_buffer, 100, &bytes_read) == FILE_SYSTEM_SUCCESS);
    CHECK(bytes_read == 100 && memcmp(read_buffer, payload + 300, 100) == 0);
    CHECK(game_pak_read(pak, entry_index, 40, read_buffer, 80, &bytes_read) == FILE_SYSTEM_SUCCESS);
    CHECK(bytes_read == 80 && memcmp(read_buffer, payload + 40, 80) == 0);
    CHECK(game_pak_read(pak, entry_index, 480, read_buffer, 100, &bytes_read) == FILE_SYSTEM_SUCCESS);
    CHECK(bytes_read == 32 && memcmp(read_buffer, payload + 480, 32) == 0);

    struct stat info;
    CHECK(stat(pak_path, &info) == 0 && info.st_size > 256);
    CHECK(truncate(pak_path, info.st_size - 256) == 0);
    CHECK(game_pak_read(pak, entry_index, 0, read_buffer, sizeof(payload), &bytes_read) ==
          FILE_SYSTEM_IO_DEVICE_ERROR);
    CHECK(bytes_read == 0);

    game_pak_close(pak);
    unlink(pak_path);
}

void test_game_pak(RuntimeContext *runtime, const char *root_dir, const char *drive_c)
{
    test_pak_negative_cases(root_dir);
    test_pak_stress(root_dir);
    test_pak_positional_and_truncated_reads(root_dir);

    char pak_layer[FILE_SYSTEM_PATH_CAPACITY];
    snprintf(pak_layer, sizeof(pak_layer), "%s/PakLayer", root_dir);
    CHECK(!mkdir(pak_layer, 0700));
    char pak_file[FILE_SYSTEM_PATH_CAPACITY];
    int written = snprintf(pak_file, sizeof(pak_file), "%s/game.pak", pak_layer);
    CHECK(written > 0 && (size_t)written < sizeof(pak_file));

    unsigned char data_a[1024];
    for (size_t i = 0; i < sizeof(data_a); ++i)
        data_a[i] = (unsigned char)((i * 13u + 5u) & 0xffu);
    const unsigned char data_b[] = "OriginalPakContent";
    const unsigned char data_long[] = "DeepLongPathPayload";

    enum { DEPTH = 12 };
    const char *comp_name = "VeryLongDirectoryComponentNameForTestingPathsOver500Bytes";
    PakBuilderEntry entries[20];
    uint32_t count = 0;

    entries[count++] = (PakBuilderEntry){GAME_PAK_NO_PARENT, 1, 3, "", "", GAME_PAK_ENTRY_DIR, NULL, 0, 0, 0, 0, 0};
    entries[count++] = (PakBuilderEntry){0, 4, 2, "Dir", "dir", GAME_PAK_ENTRY_DIR, NULL, 0, 0, 0, 0, 0};
    entries[count++] = (PakBuilderEntry){0, 0, 0, "Empty.bin", "empty.bin", GAME_PAK_ENTRY_FILE, (const unsigned char *)"", 0, 0, 0, 0, 0};
    entries[count++] = (PakBuilderEntry){0, 6, 1, (char *)comp_name, "verylongdirectorycomponentnamefortestingpathsover500bytes", GAME_PAK_ENTRY_DIR, NULL, 0, 0, 0, 0, 0};
    entries[count++] = (PakBuilderEntry){1, 0, 0, "SubFile.BIN", "dir/subfile.bin", GAME_PAK_ENTRY_FILE, data_a, sizeof(data_a), 0, 0, 0, 0};
    entries[count++] = (PakBuilderEntry){1, 0, 0, "TruncMe.dat", "dir/truncme.dat", GAME_PAK_ENTRY_FILE, data_b, sizeof(data_b) - 1, 0, 0, 0, 0};

    char deep_key[FILE_SYSTEM_PATH_CAPACITY];
    strcpy(deep_key, "verylongdirectorycomponentnamefortestingpathsover500bytes");
    uint32_t parent = 3;
    for (int d = 1; d < DEPTH; ++d) {
        size_t cur_len = strlen(deep_key);
        snprintf(deep_key + cur_len, sizeof(deep_key) - cur_len, "/%s",
                 "verylongdirectorycomponentnamefortestingpathsover500bytes");
        uint32_t idx = count++;
        entries[idx] = (PakBuilderEntry){
            parent, idx + 1, 1, (char *)comp_name, strdup(deep_key), GAME_PAK_ENTRY_DIR, NULL, 0, 0, 0, 0, 0
        };
        parent = idx;
    }
    size_t cur_len = strlen(deep_key);
    snprintf(deep_key + cur_len, sizeof(deep_key) - cur_len, "/deep.txt");
    entries[count++] = (PakBuilderEntry){
        parent, 0, 0, "Deep.txt", strdup(deep_key), GAME_PAK_ENTRY_FILE, data_long, sizeof(data_long) - 1, 0, 0, 0, 0
    };

    write_test_pak(pak_file, entries, count);
    CHECK(strlen(deep_key) > 500);

    FileSystemState *state = file_system_lock_state(runtime);
    CHECK(state);
    state->drive_c_read_layers[0] = pak_layer;
    state->drive_c_read_layers[1] = NULL;
    file_system_unlock_state();

    FileSystemReply qreply = pak_exec(runtime, FILE_SYSTEM_OP_QUERY_PATH,
        (FileSystemRequest){.arguments.query_path = "C:\\DIR\\subfile.bin"}, FILE_SYSTEM_SUCCESS);
    CHECK(!qreply.value.info.directory && qreply.value.info.size == sizeof(data_a));
    CHECK(qreply.value.info.identity.valid && qreply.value.info.identity.file != 0);

    ServerHandle h_a = pak_open(runtime, "C:\\dIr\\SUBFILE.bin", FILE_SYSTEM_READ_DATA,
                                FILE_SYSTEM_OPEN_NON_DIRECTORY, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    unsigned char read_buf[sizeof(data_a)];
    FileSystemReply r = pak_exec(runtime, FILE_SYSTEM_OP_READ,
        (FileSystemRequest){.handle = h_a, .arguments.read = {read_buf, 128, FILE_SYSTEM_USE_FILE_POSITION, 0}},
        FILE_SYSTEM_SUCCESS);
    CHECK(r.io.information == 128 && memcmp(read_buf, data_a, 128) == 0);

    r = pak_exec(runtime, FILE_SYSTEM_OP_READ,
        (FileSystemRequest){.handle = h_a, .arguments.read = {read_buf, 256, 512, 0}},
        FILE_SYSTEM_SUCCESS);
    CHECK(r.io.information == 256 && memcmp(read_buf, data_a + 512, 256) == 0);

    r = pak_exec(runtime, FILE_SYSTEM_OP_SEEK,
        (FileSystemRequest){.handle = h_a, .arguments.seek = {10, FILE_SYSTEM_SEEK_CURRENT}},
        FILE_SYSTEM_SUCCESS);
    CHECK(r.value.position == 138);
    r = pak_exec(runtime, FILE_SYSTEM_OP_SEEK,
        (FileSystemRequest){.handle = h_a, .arguments.seek = {-4, FILE_SYSTEM_SEEK_END}},
        FILE_SYSTEM_SUCCESS);
    CHECK(r.value.position == sizeof(data_a) - 4);
    r = pak_exec(runtime, FILE_SYSTEM_OP_READ,
        (FileSystemRequest){.handle = h_a, .arguments.read = {read_buf, 32, FILE_SYSTEM_USE_FILE_POSITION, 0}},
        FILE_SYSTEM_SUCCESS);
    CHECK(r.io.information == 4 && memcmp(read_buf, data_a + sizeof(data_a) - 4, 4) == 0);
    pak_exec(runtime, FILE_SYSTEM_OP_READ,
        (FileSystemRequest){.handle = h_a, .arguments.read = {read_buf, 16, FILE_SYSTEM_USE_FILE_POSITION, 0}},
        FILE_SYSTEM_END_OF_FILE);
    pak_exec(runtime, FILE_SYSTEM_OP_READ,
        (FileSystemRequest){.handle = h_a, .arguments.read = {read_buf, 0, 0, 0}},
        FILE_SYSTEM_SUCCESS);

    FileSystemDescriptor exported = {.descriptor = -1};
    CHECK(file_system_export_descriptor(runtime, NULL, h_a, FILE_SYSTEM_READ_DATA, true, &exported) == FILE_SYSTEM_SUCCESS);
    CHECK(exported.descriptor >= 0 && exported.name != NULL);
    struct stat exp_stat;
    CHECK(fstat(exported.descriptor, &exp_stat) == 0 && (size_t)exp_stat.st_size == sizeof(data_a));
    unsigned char exp_buf[sizeof(data_a)];
    CHECK(pread(exported.descriptor, exp_buf, sizeof(exp_buf), 0) == (ssize_t)sizeof(exp_buf));
    CHECK(memcmp(exp_buf, data_a, sizeof(data_a)) == 0);
    close(exported.descriptor);
    free(exported.name);

    pak_close(runtime, h_a);

    ServerHandle h_empty = pak_open(runtime, "C:\\empty.bin", FILE_SYSTEM_READ_DATA,
                                    FILE_SYSTEM_OPEN_NON_DIRECTORY, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    pak_exec(runtime, FILE_SYSTEM_OP_READ,
        (FileSystemRequest){.handle = h_empty, .arguments.read = {read_buf, 16, 0, 0}},
        FILE_SYSTEM_END_OF_FILE);
    pak_close(runtime, h_empty);

    char win_deep[FILE_SYSTEM_PATH_CAPACITY];
    written = snprintf(win_deep, sizeof(win_deep), "C:\\%s", deep_key);
    CHECK(written > 0 && (size_t)written < sizeof(win_deep));
    for (char *c = win_deep; *c; ++c)
        if (*c == '/') *c = '\\';
    ServerHandle h_deep = pak_open(runtime, win_deep, FILE_SYSTEM_READ_DATA,
                                   FILE_SYSTEM_OPEN_NON_DIRECTORY, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    r = pak_exec(runtime, FILE_SYSTEM_OP_READ,
        (FileSystemRequest){.handle = h_deep, .arguments.read = {read_buf, sizeof(data_long) - 1, 0, 0}},
        FILE_SYSTEM_SUCCESS);
    CHECK(r.io.information == sizeof(data_long) - 1 && memcmp(read_buf, data_long, sizeof(data_long) - 1) == 0);
    pak_close(runtime, h_deep);

    char native_subfile[FILE_SYSTEM_PATH_CAPACITY];
    char native_dir[FILE_SYSTEM_PATH_CAPACITY];
    char native_resolved[FILE_SYSTEM_PATH_CAPACITY];
    snprintf(native_subfile, sizeof(native_subfile), "%s/Dir/SubFile.BIN", drive_c);
    snprintf(native_dir, sizeof(native_dir), "%s/Dir", drive_c);
    struct stat native_stat_info = {0};
    const FileSystemNativeStatOptions stat_options = {
        .out_info = &native_stat_info,
        .out_resolved = native_resolved,
        .capacity = sizeof(native_resolved)
    };
    CHECK(file_system_native_stat(runtime, native_subfile, &stat_options) == 0);
    CHECK(S_ISREG(native_stat_info.st_mode) && (size_t)native_stat_info.st_size == sizeof(data_a));

    char small_resolved[8];
    const FileSystemNativeStatOptions small_options = {
        .out_info = &native_stat_info,
        .out_resolved = small_resolved,
        .capacity = sizeof(small_resolved)
    };
    CHECK(file_system_native_stat(runtime, native_subfile, &small_options) == -1 && errno == ENAMETOOLONG);

    char read_layer_dir[FILE_SYSTEM_PATH_CAPACITY];
    char read_layer_override[FILE_SYSTEM_PATH_CAPACITY];
    written = snprintf(read_layer_dir, sizeof(read_layer_dir), "%s/Dir", pak_layer);
    CHECK(written > 0 && (size_t)written < sizeof(read_layer_dir));
    written = snprintf(read_layer_override, sizeof(read_layer_override), "%s/Dir/SubFile.BIN", pak_layer);
    CHECK(written > 0 && (size_t)written < sizeof(read_layer_override));
    CHECK(!mkdir(read_layer_dir, 0700));
    FILE *override_file = fopen(read_layer_override, "wb");
    CHECK(override_file && fwrite("LAYER_OVR", 1, 9, override_file) == 9 && !fclose(override_file));
    CHECK(file_system_native_stat(runtime, native_subfile, &stat_options) == 0);
    CHECK(strcmp(native_resolved, read_layer_override) == 0 && native_stat_info.st_size == 9);
    int override_fd = file_system_open_native_read(runtime, native_subfile);
    CHECK(override_fd >= 0);
    CHECK(read(override_fd, read_buf, 9) == 9 && memcmp(read_buf, "LAYER_OVR", 9) == 0);
    close(override_fd);
    CHECK(!unlink(read_layer_override) && !rmdir(read_layer_dir));

    int native_fd = file_system_open_native_read(runtime, native_subfile);
    CHECK(native_fd >= 0);
    CHECK(read(native_fd, read_buf, sizeof(data_a)) == (ssize_t)sizeof(data_a));
    CHECK(memcmp(read_buf, data_a, sizeof(data_a)) == 0);
    close(native_fd);
    CHECK(file_system_open_native_read(runtime, native_dir) == -1 && errno == EISDIR);

    ServerHandle h_cow = pak_open(runtime, "C:\\Dir\\SubFile.BIN", PAK_READ_WRITE,
                                  FILE_SYSTEM_OPEN_NON_DIRECTORY, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    const char patch[] = "PATCHED!";
    pak_exec(runtime, FILE_SYSTEM_OP_WRITE,
        (FileSystemRequest){.handle = h_cow, .arguments.write = {patch, sizeof(patch) - 1, 4, 0}},
        FILE_SYSTEM_SUCCESS);
    r = pak_exec(runtime, FILE_SYSTEM_OP_READ,
        (FileSystemRequest){.handle = h_cow, .arguments.read = {read_buf, 16, 0, 0}},
        FILE_SYSTEM_SUCCESS);
    CHECK(r.io.information == 16 && memcmp(read_buf, data_a, 4) == 0 && memcmp(read_buf + 4, patch, 8) == 0);
    pak_close(runtime, h_cow);

    ServerHandle h_trunc = pak_open(runtime, "C:\\Dir\\TruncMe.dat", PAK_READ_WRITE,
                                    FILE_SYSTEM_OPEN_NON_DIRECTORY, FILE_SYSTEM_OVERWRITE_EXISTING, FILE_SYSTEM_SUCCESS);
    r = pak_exec(runtime, FILE_SYSTEM_OP_QUERY, (FileSystemRequest){.handle = h_trunc}, FILE_SYSTEM_SUCCESS);
    CHECK(r.value.info.size == 0);
    pak_exec(runtime, FILE_SYSTEM_OP_WRITE,
        (FileSystemRequest){.handle = h_trunc, .arguments.write = {"NEW", 3, 0, 0}},
        FILE_SYSTEM_SUCCESS);
    pak_close(runtime, h_trunc);

    ServerHandle h_ren = pak_open(runtime, "C:\\Empty.bin", FILE_SYSTEM_DELETE_ACCESS | FILE_SYSTEM_READ_DATA,
                                  FILE_SYSTEM_OPEN_NON_DIRECTORY, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    pak_exec(runtime, FILE_SYSTEM_OP_RENAME,
        (FileSystemRequest){.handle = h_ren, .arguments.rename = {"C:\\RenamedEmpty.bin", false}},
        FILE_SYSTEM_SUCCESS);
    pak_close(runtime, h_ren);
    pak_open(runtime, "C:\\Empty.bin", FILE_SYSTEM_READ_DATA,
             FILE_SYSTEM_OPEN_NON_DIRECTORY, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_NAME_NOT_FOUND);
    ServerHandle h_ren_check = pak_open(runtime, "C:\\RenamedEmpty.bin", FILE_SYSTEM_READ_DATA,
                                        FILE_SYSTEM_OPEN_NON_DIRECTORY, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    pak_close(runtime, h_ren_check);

    ServerHandle h_del = pak_open(runtime, "C:\\Dir\\TruncMe.dat", FILE_SYSTEM_DELETE_ACCESS,
                                  FILE_SYSTEM_OPEN_NON_DIRECTORY, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    pak_exec(runtime, FILE_SYSTEM_OP_SET_DELETE,
        (FileSystemRequest){.handle = h_del, .arguments.delete_pending = true}, FILE_SYSTEM_SUCCESS);
    pak_close(runtime, h_del);
    pak_open(runtime, "C:\\Dir\\TruncMe.dat", FILE_SYSTEM_READ_DATA,
             FILE_SYSTEM_OPEN_NON_DIRECTORY, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_NAME_NOT_FOUND);

    char native_truncme[FILE_SYSTEM_PATH_CAPACITY];
    snprintf(native_truncme, sizeof(native_truncme), "%s/Dir/TruncMe.dat", drive_c);
    CHECK(file_system_native_stat(runtime, native_truncme, &stat_options) == -1 && errno == ENOENT);
    CHECK(file_system_open_native_read(runtime, native_truncme) == -1 && errno == ENOENT);
    native_fd = file_system_open_native_read(runtime, native_subfile);
    CHECK(native_fd >= 0);
    CHECK(read(native_fd, read_buf, 16) == 16 && memcmp(read_buf + 4, patch, 8) == 0);
    close(native_fd);

    ServerHandle h_dir = pak_open(runtime, "C:\\Dir", FILE_SYSTEM_READ_DATA,
                                  FILE_SYSTEM_OPEN_DIRECTORY, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    FileSystemDirectoryEntry dir_entries[8];
    FileSystemReply enum_reply = pak_exec(runtime, FILE_SYSTEM_OP_ENUMERATE,
        (FileSystemRequest){.handle = h_dir, .arguments.enumerate = {NULL, 0, dir_entries, 8, true}},
        FILE_SYSTEM_SUCCESS);
    bool saw_subfile = false, saw_truncme = false;
    for (uint64_t i = 0; i < enum_reply.io.information; ++i) {
        if (dir_entries[i].name_length == 11 && dir_entries[i].name[0] == 'S')
            saw_subfile = true;
        if (dir_entries[i].name_length == 11 && dir_entries[i].name[0] == 'T')
            saw_truncme = true;
    }
    CHECK(saw_subfile && !saw_truncme);
    pak_close(runtime, h_dir);

    state = file_system_lock_state(runtime);
    CHECK(state);
    state->drive_c_read_layers[0] = NULL;
    state->drive_c_read_layers[1] = NULL;
    file_system_release_game_pak_locked(state);
    file_system_invalidate_stats(state);
    file_system_unlock_state();

    char cleanup[FILE_SYSTEM_PATH_CAPACITY];
    snprintf(cleanup, sizeof(cleanup), "%s/Dir/SubFile.BIN", drive_c);
    unlink(cleanup);
    snprintf(cleanup, sizeof(cleanup), "%s/Dir/.wh.truncme.dat", drive_c);
    unlink(cleanup);
    snprintf(cleanup, sizeof(cleanup), "%s/Dir", drive_c);
    rmdir(cleanup);
    snprintf(cleanup, sizeof(cleanup), "%s/.wh.empty.bin", drive_c);
    unlink(cleanup);
    snprintf(cleanup, sizeof(cleanup), "%s/RenamedEmpty.bin", drive_c);
    unlink(cleanup);
    unlink(pak_file);
    rmdir(pak_layer);
    for (uint32_t i = 6; i < count; ++i)
        free(entries[i].key);
}

static void test_ancestor_pak_mount(RuntimeContext *runtime, const char *root)
{
    char layer_dir[FILE_SYSTEM_PATH_CAPACITY];
    char games_dir[FILE_SYSTEM_PATH_CAPACITY];
    char slug_dir[FILE_SYSTEM_PATH_CAPACITY];
    char pak_file[FILE_SYSTEM_PATH_CAPACITY];
    CHECK(snprintf(layer_dir, sizeof(layer_dir), "%s/ancestor_layer", root) < (int)sizeof(layer_dir));
    CHECK(snprintf(games_dir, sizeof(games_dir), "%s/ancestor_layer/Games", root) < (int)sizeof(games_dir));
    CHECK(snprintf(slug_dir, sizeof(slug_dir), "%s/ancestor_layer/Games/A_Short_Hike", root) < (int)sizeof(slug_dir));
    CHECK(snprintf(pak_file, sizeof(pak_file), "%s/ancestor_layer/Games/A_Short_Hike/game.pak", root) < (int)sizeof(pak_file));
    CHECK(mkdir(layer_dir, 0700) == 0);
    CHECK(mkdir(games_dir, 0700) == 0);
    CHECK(mkdir(slug_dir, 0700) == 0);

    static const unsigned char boot_data[] = "boot-ok";
    PakBuilderEntry entries[3] = {
        {GAME_PAK_NO_PARENT, 1, 1, "", "", GAME_PAK_ENTRY_DIR, NULL, 0, 0, 0, 0, 0},
        {0, 2, 1, "AShortHike_Data", "ashorthike_data", GAME_PAK_ENTRY_DIR, NULL, 0, 0, 0, 0, 0},
        {1, 0, 0, "boot.config", "ashorthike_data/boot.config", GAME_PAK_ENTRY_FILE,
         boot_data, sizeof(boot_data) - 1, 0, 0, 0, 0},
    };
    write_test_pak(pak_file, entries, 3);

    FileSystemState *state = file_system_lock_state(runtime);
    CHECK(state);
    state->drive_c_read_layers[0] = layer_dir;
    state->drive_c_read_layers[1] = NULL;
    file_system_release_game_pak_locked(state);
    file_system_invalidate_stats(state);
    file_system_unlock_state();

    FileSystemReply query_reply = pak_exec(runtime, FILE_SYSTEM_OP_QUERY_PATH,
        (FileSystemRequest){.arguments.query_path = "C:\\Games\\A_Short_Hike\\AShortHike_Data"},
        FILE_SYSTEM_SUCCESS);
    CHECK(query_reply.value.info.directory);

    state = file_system_lock_state(runtime);
    CHECK(state && state->game_pak != NULL);
    CHECK(strcmp(game_pak_mount_prefix(state->game_pak), "Games/A_Short_Hike") == 0);
    file_system_unlock_state();

    ServerHandle boot_handle = pak_open(runtime, "C:\\Games\\A_Short_Hike\\AShortHike_Data\\boot.config",
        FILE_SYSTEM_READ_DATA, FILE_SYSTEM_OPEN_NON_DIRECTORY, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    unsigned char read_buffer[16];
    FileSystemReply read_reply = pak_exec(runtime, FILE_SYSTEM_OP_READ,
        (FileSystemRequest){.handle = boot_handle, .arguments.read = {read_buffer, sizeof(boot_data) - 1, 0, 0}},
        FILE_SYSTEM_SUCCESS);
    CHECK(read_reply.io.information == sizeof(boot_data) - 1);
    CHECK(memcmp(read_buffer, boot_data, sizeof(boot_data) - 1) == 0);
    pak_close(runtime, boot_handle);

    ServerHandle root_handle = pak_open(runtime, "C:\\Games\\A_Short_Hike", FILE_SYSTEM_READ_DATA,
        FILE_SYSTEM_OPEN_DIRECTORY, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    FileSystemDirectoryEntry root_entries[4];
    FileSystemReply enum_root = pak_exec(runtime, FILE_SYSTEM_OP_ENUMERATE,
        (FileSystemRequest){.handle = root_handle, .arguments.enumerate = {NULL, 0, root_entries, 4, true}},
        FILE_SYSTEM_SUCCESS);
    bool saw_data_dir = false;
    for (uint64_t entry_index = 0; entry_index < enum_root.io.information; ++entry_index) {
        if (root_entries[entry_index].name_length == 15)
            saw_data_dir = true;
    }
    CHECK(saw_data_dir);
    pak_close(runtime, root_handle);

    ServerHandle data_handle = pak_open(runtime, "C:\\Games\\A_Short_Hike\\AShortHike_Data", FILE_SYSTEM_READ_DATA,
        FILE_SYSTEM_OPEN_DIRECTORY, FILE_SYSTEM_OPEN_EXISTING, FILE_SYSTEM_SUCCESS);
    FileSystemDirectoryEntry data_entries[4];
    FileSystemReply enum_data = pak_exec(runtime, FILE_SYSTEM_OP_ENUMERATE,
        (FileSystemRequest){.handle = data_handle, .arguments.enumerate = {NULL, 0, data_entries, 4, true}},
        FILE_SYSTEM_SUCCESS);
    bool saw_boot = false;
    for (uint64_t entry_index = 0; entry_index < enum_data.io.information; ++entry_index) {
        if (data_entries[entry_index].name_length == 11)
            saw_boot = true;
    }
    CHECK(saw_boot);
    pak_close(runtime, data_handle);

    state = file_system_lock_state(runtime);
    CHECK(state);
    state->drive_c_read_layers[0] = NULL;
    file_system_release_game_pak_locked(state);
    file_system_invalidate_stats(state);
    file_system_unlock_state();

    unlink(pak_file);
    rmdir(slug_dir);
    rmdir(games_dir);
    rmdir(layer_dir);
}

static void test_negative_pak_probe_cache(RuntimeContext *runtime, const char *root)
{
    char layer_dir[FILE_SYSTEM_PATH_CAPACITY];
    snprintf(layer_dir, sizeof(layer_dir), "%s/no_pak_layer", root);
    CHECK(mkdir(layer_dir, 0700) == 0);

    FileSystemState *state = file_system_lock_state(runtime);
    CHECK(state);
    state->drive_c_read_layers[0] = layer_dir;
    state->drive_c_read_layers[1] = NULL;
    file_system_release_game_pak_locked(state);
    file_system_invalidate_stats(state);
    file_system_unlock_state();

    for (unsigned int file_index = 0; file_index < 40; ++file_index) {
        char query_path[FILE_SYSTEM_PATH_CAPACITY];
        snprintf(query_path, sizeof(query_path), "C:\\Games\\NoPakGame\\Data\\file_%02u.dat", file_index);
        pak_exec(runtime, FILE_SYSTEM_OP_QUERY_PATH,
            (FileSystemRequest){.arguments.query_path = query_path},
            FILE_SYSTEM_PATH_NOT_FOUND);
    }

    state = file_system_lock_state(runtime);
    CHECK(state && state->game_pak == NULL);
    CHECK(state->game_pak_missed_count == 3);
    file_system_unlock_state();

    pak_exec(runtime, FILE_SYSTEM_OP_QUERY_PATH,
        (FileSystemRequest){.arguments.query_path = "C:\\gAmEs\\nOpAkGaMe\\dAtA\\other.dat"},
        FILE_SYSTEM_PATH_NOT_FOUND);

    state = file_system_lock_state(runtime);
    CHECK(state && state->game_pak_missed_count == 3);
    state->drive_c_read_layers[0] = NULL;
    file_system_release_game_pak_locked(state);
    file_system_invalidate_stats(state);
    file_system_unlock_state();

    rmdir(layer_dir);
}

void test_game_pak_suite_extended(RuntimeContext *runtime, const char *root)
{
    test_ancestor_pak_mount(runtime, root);
    test_negative_pak_probe_cache(runtime, root);
}
