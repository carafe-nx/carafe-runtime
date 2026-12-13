#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "memory_internal.h"

enum {
    PE_DOS_SIZE = 64,
    PE_DOS_MAGIC = 0x5a4d,
    PE_NT_POINTER = 60,
    PE_WINE_SIGNATURE_SIZE = 32,
    PE_NT_SIZE = 24,
    PE_SIGNATURE = 0x00004550,
    PE_MACHINE = 4,
    PE_SECTION_COUNT = 6,
    PE_SYMBOL_TABLE = 12,
    PE_SYMBOL_COUNT = 16,
    PE_OPTIONAL_SIZE = 20,
    PE_CHARACTERISTICS = 22,
    PE_MACHINE_I386 = 0x014c,
    PE_MACHINE_AMD64 = 0x8664,
    PE_MAGIC_32 = 0x010b,
    PE_MAGIC_64 = 0x020b,
    PE_MAX_SECTIONS = 128,
    PE_MAX_OPTIONAL = 4096,
    PE_SECTION_SIZE = 40,
    PE_SIZE_OF_CODE = 4,
    PE_ENTRY = 16,
    PE_BASE_64 = 24,
    PE_BASE_32 = 28,
    PE_SECTION_ALIGNMENT = 32,
    PE_OS_MAJOR = 40,
    PE_OS_MINOR = 42,
    PE_SUBSYSTEM_MAJOR = 48,
    PE_SUBSYSTEM_MINOR = 50,
    PE_SIZE_OF_IMAGE = 56,
    PE_SIZE_OF_HEADERS = 60,
    PE_CHECKSUM = 64,
    PE_SUBSYSTEM = 68,
    PE_DLL_CHARACTERISTICS = 70,
    PE_STACK_RESERVE = 72,
    PE_STACK_COMMIT_32 = 76,
    PE_STACK_COMMIT_64 = 80,
    PE_DIRECTORY_TABLE_32 = 96,
    PE_DIRECTORY_TABLE_64 = 112,
    PE_DIRECTORY_SIZE = 8,
    PE_DIRECTORY_RESOURCE = 2,
    PE_DIRECTORY_RELOCATION = 5,
    PE_DIRECTORY_LOAD_CONFIG = 10,
    PE_DIRECTORY_MANAGED = 14,
    PE_SECTION_VIRTUAL_SIZE = 8,
    PE_SECTION_VIRTUAL_ADDRESS = 12,
    PE_SECTION_RAW_SIZE = 16,
    PE_SECTION_RAW_OFFSET = 20,
    PE_SECTION_FLAGS = 36,
    PE_SECTION_EXECUTABLE = 0x20000000,
    PE_SECTOR_ALIGN = 0x1ff,
    PE_RELOCATIONS_STRIPPED = 1,
    PE_DLL_DYNAMIC_BASE = 0x40,
    PE_CLR_HEADER_SIZE = 20,
    PE_CLR_MAJOR = 4,
    PE_CLR_MINOR = 6,
    PE_CLR_FLAGS = 16,
    PE_CLR_IL_ONLY = 1,
    PE_CLR_32_BIT_REQUIRED = 2,
    PE_CLR_32_BIT_PREFERRED = 0x20000,
    PE_CHPE_POINTER_32 = 0x7c,
    PE_CHPE_POINTER_64 = 0xc8
};

enum {
    PE_RESOURCE_DIRECTORY_SIZE = 16,
    PE_RESOURCE_ENTRY_SIZE = 8,
    PE_RESOURCE_NAMED_COUNT = 12,
    PE_RESOURCE_ID_COUNT = 14,
    PE_RESOURCE_VERSION = 16,
    PE_RESOURCE_VERSION_ID = 1,
    PE_RESOURCE_ENGLISH_US = 0x0409,
    PE_RESOURCE_BATCH_ENTRIES = 32
};

#define PE_RESOURCE_SUBDIRECTORY UINT32_C(0x80000000)
#define PE_SECTION_SHARED UINT32_C(0x10000000)
#define PE_SECTION_WRITE UINT32_C(0x80000000)
#define PE_SECTION_SHARED_WRITE (PE_SECTION_SHARED | PE_SECTION_WRITE)

typedef struct ImageHeaders {
    int descriptor;
    uint64_t file_size;
    uint64_t header_end;
    uint8_t *optional;
    uint16_t optional_size;
    uint16_t section_count;
    bool pe32;
} ImageHeaders;

typedef struct ImageDirectory {
    uint32_t address;
    uint32_t size;
} ImageDirectory;

static uint16_t little_u16(const uint8_t *bytes)
{
    return (uint16_t)(bytes[0] | (uint16_t)bytes[1] << 8);
}

static uint32_t little_u32(const uint8_t *bytes)
{
    return little_u16(bytes) | (uint32_t)little_u16(bytes + 2) << 16;
}

static uint64_t little_u64(const uint8_t *bytes)
{
    return little_u32(bytes) | (uint64_t)little_u32(bytes + 4) << 32;
}

static RuntimeStatus read_image_bytes(const ImageHeaders *headers, uint64_t offset, void *data, size_t size)
{
    if (offset > headers->file_size || size > headers->file_size - offset)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    uint8_t *cursor = data;
    while (size) {
        ssize_t count = pread(headers->descriptor, cursor, size, (off_t)offset);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return count ? RUNTIME_STATUS_IO_ERROR : RUNTIME_STATUS_INVALID_ARGUMENT;
        cursor += count;
        offset += (uint64_t)count;
        size -= (size_t)count;
    }
    return RUNTIME_STATUS_OK;
}

static ImageDirectory image_directory(const ImageHeaders *headers, unsigned int index)
{
    size_t table = headers->pe32 ? PE_DIRECTORY_TABLE_32 : PE_DIRECTORY_TABLE_64;
    size_t offset = table + index * PE_DIRECTORY_SIZE;
    if (offset + PE_DIRECTORY_SIZE > headers->optional_size ||
        index >= little_u32(headers->optional + table - sizeof(uint32_t)))
        return (ImageDirectory){0};
    uint32_t address = little_u32(headers->optional + offset);
    uint32_t size = little_u32(headers->optional + offset + sizeof(uint32_t));
    return address && size ? (ImageDirectory){address, size} : (ImageDirectory){0};
}

static const uint8_t *image_section(const ImageHeaders *headers, size_t index)
{
    return headers->optional + headers->optional_size + index * PE_SECTION_SIZE;
}

static bool image_directory_offset(const ImageHeaders *headers, ImageDirectory directory,
                                   uint32_t alignment, size_t size, uint64_t *file_offset)
{
    if (!directory.address || size > directory.size)
        return false;
    if (alignment < MEMORY_PAGE_SIZE) {
        *file_offset = directory.address;
        return *file_offset <= headers->file_size && size <= headers->file_size - *file_offset;
    }
    for (size_t index = 0; index < headers->section_count; ++index) {
        const uint8_t *section = image_section(headers, index);
        uint32_t address = little_u32(section + PE_SECTION_VIRTUAL_ADDRESS);
        uint32_t raw_size = little_u32(section + PE_SECTION_RAW_SIZE);
        if (directory.address < address)
            continue;
        uint32_t offset = directory.address - address;
        if (offset <= raw_size && size <= raw_size - offset) {
            *file_offset = (uint64_t)little_u32(section + PE_SECTION_RAW_OFFSET) + offset;
            return *file_offset <= headers->file_size && size <= headers->file_size - *file_offset;
        }
    }
    return false;
}

static bool read_image_directory(const ImageHeaders *headers, ImageDirectory directory,
                                 uint32_t alignment, void *buffer, size_t size)
{
    uint64_t offset;
    return image_directory_offset(headers, directory, alignment, size, &offset) &&
           read_image_bytes(headers, offset, buffer, size) == RUNTIME_STATUS_OK;
}

typedef struct ImageResources {
    const ImageHeaders *headers;
    ImageDirectory directory;
    uint32_t alignment;
} ImageResources;

static RuntimeStatus read_resource_bytes(const ImageResources *resources, uint32_t offset,
                                         void *buffer, size_t size)
{
    ImageDirectory directory = resources->directory;
    if (offset > directory.size || offset > UINT32_MAX - directory.address)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    directory.address += offset;
    directory.size -= offset;
    uint64_t file_offset;
    if (!image_directory_offset(resources->headers, directory, resources->alignment, size, &file_offset))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return read_image_bytes(resources->headers, file_offset, buffer, size);
}

static RuntimeStatus find_resource_entry(const ImageResources *resources, uint32_t offset, uint32_t id,
                                         uint32_t *selected)
{
    uint8_t header[PE_RESOURCE_DIRECTORY_SIZE];
    RuntimeStatus status = read_resource_bytes(resources, offset, header, sizeof(header));
    if (status != RUNTIME_STATUS_OK)
        return status;
    offset += sizeof(header);
    uint32_t named_bytes = little_u16(header + PE_RESOURCE_NAMED_COUNT) * PE_RESOURCE_ENTRY_SIZE;
    if (named_bytes > resources->directory.size - offset)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    offset += named_bytes;
    uint32_t count = little_u16(header + PE_RESOURCE_ID_COUNT);
    if (count > (resources->directory.size - offset) / PE_RESOURCE_ENTRY_SIZE)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *selected = 0;
    uint8_t entries[PE_RESOURCE_BATCH_ENTRIES * PE_RESOURCE_ENTRY_SIZE];
    while (count) {
        uint32_t batch = count < PE_RESOURCE_BATCH_ENTRIES ? count : PE_RESOURCE_BATCH_ENTRIES;
        status = read_resource_bytes(resources, offset, entries, batch * PE_RESOURCE_ENTRY_SIZE);
        if (status != RUNTIME_STATUS_OK)
            return status;
        for (uint32_t index = 0; index < batch; ++index) {
            const uint8_t *entry = entries + index * PE_RESOURCE_ENTRY_SIZE;
            uint32_t identifier = little_u32(entry);
            uint32_t encoded = little_u32(entry + sizeof(uint32_t));
            uint32_t target = encoded & ~PE_RESOURCE_SUBDIRECTORY;
            if (!target || target >= resources->directory.size || !!id != !!(encoded & PE_RESOURCE_SUBDIRECTORY))
                continue;
            if (identifier == (id ? id : PE_RESOURCE_ENGLISH_US)) {
                *selected = target;
                return RUNTIME_STATUS_OK;
            }
            if (!id && (!*selected || !identifier))
                *selected = target;
        }
        offset += batch * PE_RESOURCE_ENTRY_SIZE;
        count -= batch;
    }
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus read_version_resource(const ImageHeaders *headers, const MemoryImageInfo *image,
                                           uint8_t **version, uint32_t *version_size)
{
    ImageResources resources = {headers, image_directory(headers, PE_DIRECTORY_RESOURCE), image->alignment};
    if (!resources.directory.size || (image->features & (MEMORY_IMAGE_WINE_BUILTIN | MEMORY_IMAGE_WINE_PLACEHOLDER)))
        return RUNTIME_STATUS_OK;
    static const uint32_t identifiers[] = {PE_RESOURCE_VERSION, PE_RESOURCE_VERSION_ID, 0};
    uint32_t offset = 0;
    for (size_t index = 0; index < sizeof(identifiers) / sizeof(*identifiers); ++index) {
        RuntimeStatus status = find_resource_entry(&resources, offset, identifiers[index], &offset);
        if (status == RUNTIME_STATUS_INVALID_ARGUMENT)
            return RUNTIME_STATUS_OK;
        if (status != RUNTIME_STATUS_OK || !offset)
            return status;
    }
    uint8_t entry[PE_RESOURCE_DIRECTORY_SIZE];
    RuntimeStatus status = read_resource_bytes(&resources, offset, entry, sizeof(entry));
    if (status != RUNTIME_STATUS_OK)
        return status == RUNTIME_STATUS_INVALID_ARGUMENT ? RUNTIME_STATUS_OK : status;
    ImageDirectory data = {little_u32(entry), little_u32(entry + sizeof(uint32_t))};
    uint64_t file_offset;
    if (!data.size || data.size > UINT32_MAX - 3 ||
        !image_directory_offset(headers, data, image->alignment, data.size, &file_offset))
        return RUNTIME_STATUS_OK;
    uint32_t aligned_size = (data.size + 3u) & ~3u;
    uint8_t *bytes = calloc(1, aligned_size);
    if (!bytes)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    status = read_image_bytes(headers, file_offset, bytes, data.size);
    if (status != RUNTIME_STATUS_OK) {
        free(bytes);
        return status;
    }
    *version = bytes;
    *version_size = aligned_size;
    return RUNTIME_STATUS_OK;
}

static void read_managed_flags(const ImageHeaders *headers, ImageDirectory directory, MemoryImageInfo *image)
{
    uint8_t clr[PE_CLR_HEADER_SIZE];
    if (!read_image_directory(headers, directory, image->alignment, clr, sizeof(clr)))
        return;
    uint16_t major = little_u16(clr + PE_CLR_MAJOR);
    uint16_t minor = little_u16(clr + PE_CLR_MINOR);
    uint32_t flags = little_u32(clr + PE_CLR_FLAGS);
    if (major < 2 || (major == 2 && minor < 5) || !(flags & PE_CLR_IL_ONLY))
        return;
    image->image_flags |= MEMORY_IMAGE_MANAGED_IL_ONLY;
    if (headers->pe32 && !(flags & PE_CLR_32_BIT_REQUIRED))
        image->image_flags |= MEMORY_IMAGE_MANAGED_NATIVE_READY;
    if (headers->pe32 && (flags & PE_CLR_32_BIT_PREFERRED))
        image->image_flags |= MEMORY_IMAGE_MANAGED_PREFER_32_BIT;
}

static void read_hybrid_flag(const ImageHeaders *headers, MemoryImageInfo *image)
{
    ImageDirectory directory = image_directory(headers, PE_DIRECTORY_LOAD_CONFIG);
    uint8_t config[PE_CHPE_POINTER_64 + sizeof(uint64_t)];
    size_t size = headers->pe32 ? PE_CHPE_POINTER_32 + sizeof(uint32_t) : sizeof(config);
    size_t offset = headers->pe32 ? PE_CHPE_POINTER_32 : PE_CHPE_POINTER_64;
    if (read_image_directory(headers, directory, image->alignment, config, size) &&
        little_u32(config) >= size &&
        (headers->pe32 ? little_u32(config + offset) : little_u64(config + offset)))
        image->features |= MEMORY_IMAGE_HYBRID;
}

static void read_image_features(const ImageHeaders *headers, MemoryImageInfo *image)
{
    const uint8_t *optional = headers->optional;
    ImageDirectory managed = image_directory(headers, PE_DIRECTORY_MANAGED);
    ImageDirectory relocation = image_directory(headers, PE_DIRECTORY_RELOCATION);
    bool flat = image->alignment < MEMORY_PAGE_SIZE;
    bool has_code = little_u32(optional + PE_SIZE_OF_CODE) || image->entry_point || flat;
    bool has_relocs = relocation.address && !(image->characteristics & PE_RELOCATIONS_STRIPPED);
    if (flat)
        image->image_flags |= MEMORY_IMAGE_MAPPED_FLAT;
    if (!flat && (image->dll_characteristics & PE_DLL_DYNAMIC_BASE) &&
        (has_relocs || has_code) && !managed.address)
        image->image_flags |= MEMORY_IMAGE_DYNAMICALLY_RELOCATED;
    for (size_t index = 0; index < headers->section_count; ++index) {
        const uint8_t *section = image_section(headers, index);
        uint32_t address = little_u32(section + PE_SECTION_VIRTUAL_ADDRESS);
        if (address < image->header_map_size)
            image->header_map_size = address;
        has_code |= (little_u32(section + PE_SECTION_FLAGS) & PE_SECTION_EXECUTABLE) != 0;
    }
    if (has_code)
        image->features |= MEMORY_IMAGE_CONTAINS_CODE;
    image->loader_flags = managed.address != 0;
    read_managed_flags(headers, managed, image);
    read_hybrid_flag(headers, image);
}

static RuntimeStatus decode_optional_header(const ImageHeaders *headers, MemoryImageInfo *image)
{
    const uint8_t *optional = headers->optional;
    bool pe32 = headers->pe32;
    if (little_u16(optional) != (pe32 ? PE_MAGIC_32 : PE_MAGIC_64))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    uint32_t alignment = little_u32(optional + PE_SECTION_ALIGNMENT);
    uint32_t size = little_u32(optional + PE_SIZE_OF_IMAGE);
    uint32_t header_size = little_u32(optional + PE_SIZE_OF_HEADERS);
    if (!alignment || (alignment & (alignment - 1)) || !size || header_size > size)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    uint64_t mask = (alignment > MEMORY_PAGE_SIZE ? alignment : MEMORY_PAGE_SIZE) - 1;
    uint64_t map_size = ((uint64_t)size + mask) & ~mask;
    if (map_size > UINT32_MAX || headers->header_end > map_size)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    image->base = pe32 ? little_u32(optional + PE_BASE_32) : little_u64(optional + PE_BASE_64);
    image->stack_reserve = pe32 ? little_u32(optional + PE_STACK_RESERVE) :
                                 little_u64(optional + PE_STACK_RESERVE);
    image->stack_commit = pe32 ? little_u32(optional + PE_STACK_COMMIT_32) :
                                little_u64(optional + PE_STACK_COMMIT_64);
    image->entry_point = little_u32(optional + PE_ENTRY);
    image->map_size = (uint32_t)map_size;
    image->alignment = alignment;
    image->subsystem = little_u16(optional + PE_SUBSYSTEM);
    image->subsystem_minor = little_u16(optional + PE_SUBSYSTEM_MINOR);
    image->subsystem_major = little_u16(optional + PE_SUBSYSTEM_MAJOR);
    image->os_version_major = little_u16(optional + PE_OS_MAJOR);
    image->os_version_minor = little_u16(optional + PE_OS_MINOR);
    image->dll_characteristics = little_u16(optional + PE_DLL_CHARACTERISTICS);
    image->header_size = header_size < headers->header_end ? (uint32_t)headers->header_end : header_size;
    image->header_map_size = image->map_size;
    image->file_size = headers->file_size > UINT32_MAX ? UINT32_MAX : (uint32_t)headers->file_size;
    image->checksum = little_u32(optional + PE_CHECKSUM);
    read_image_features(headers, image);
    return RUNTIME_STATUS_OK;
}

static void read_wine_signature(const ImageHeaders *headers, uint64_t nt_offset, MemoryImageInfo *image)
{
    static const char builtin[] = "Wine builtin DLL";
    static const char placeholder[] = "Wine placeholder DLL";
    uint8_t signature[PE_WINE_SIGNATURE_SIZE];
    if (nt_offset < PE_DOS_SIZE + sizeof(signature) ||
        read_image_bytes(headers, PE_DOS_SIZE, signature, sizeof(signature)) != RUNTIME_STATUS_OK)
        return;
    if (!memcmp(signature, builtin, sizeof(builtin)))
        image->features |= MEMORY_IMAGE_WINE_BUILTIN;
    if (!memcmp(signature, placeholder, sizeof(placeholder)))
        image->features |= MEMORY_IMAGE_WINE_PLACEHOLDER;
}

static RuntimeStatus read_nt_headers(ImageHeaders *headers, uint64_t offset, MemoryImageInfo *image)
{
    uint8_t nt[PE_NT_SIZE];
    RuntimeStatus status = read_image_bytes(headers, offset, nt, sizeof(nt));
    if (status != RUNTIME_STATUS_OK)
        return status;
    image->machine = little_u16(nt + PE_MACHINE);
    headers->pe32 = image->machine == PE_MACHINE_I386;
    headers->section_count = little_u16(nt + PE_SECTION_COUNT);
    headers->optional_size = little_u16(nt + PE_OPTIONAL_SIZE);
    if (little_u32(nt) != PE_SIGNATURE ||
        (!headers->pe32 && image->machine != PE_MACHINE_AMD64 && image->machine != PE_MACHINE_ARM64) ||
        !headers->section_count || headers->section_count > PE_MAX_SECTIONS ||
        headers->optional_size > PE_MAX_OPTIONAL ||
        headers->optional_size < (headers->pe32 ? PE_DIRECTORY_TABLE_32 : PE_DIRECTORY_TABLE_64))
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    image->characteristics = little_u16(nt + PE_CHARACTERISTICS);
    image->debug_offset = little_u32(nt + PE_SYMBOL_TABLE);
    image->debug_size = little_u32(nt + PE_SYMBOL_COUNT);
    size_t size = headers->optional_size + headers->section_count * PE_SECTION_SIZE;
    headers->header_end = offset + sizeof(nt) + size;
    if (headers->header_end > headers->file_size)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    headers->optional = malloc(size);
    if (!headers->optional)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    status = read_image_bytes(headers, offset + sizeof(nt), headers->optional, size);
    return status == RUNTIME_STATUS_OK ? decode_optional_header(headers, image) : status;
}

static RuntimeStatus read_shared_sections(const ImageHeaders *headers, uint32_t alignment,
                                          MemoryImageSharedSections *shared)
{
    *shared = (MemoryImageSharedSections){0};
    size_t count = 0;
    for (size_t index = 0; index < headers->section_count; ++index) {
        const uint8_t *section = image_section(headers, index);
        if ((little_u32(section + PE_SECTION_FLAGS) & PE_SECTION_SHARED_WRITE) == PE_SECTION_SHARED_WRITE)
            ++count;
    }
    if (!count)
        return RUNTIME_STATUS_OK;
    MemoryImageSharedSlice *slices = calloc(count, sizeof(*slices));
    if (!slices)
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    uint64_t align_mask = (alignment > MEMORY_PAGE_SIZE ? alignment : MEMORY_PAGE_SIZE) - 1;
    uint64_t total_size = 0;
    size_t written = 0;
    for (size_t index = 0; index < headers->section_count; ++index) {
        const uint8_t *section = image_section(headers, index);
        if ((little_u32(section + PE_SECTION_FLAGS) & PE_SECTION_SHARED_WRITE) != PE_SECTION_SHARED_WRITE)
            continue;
        uint32_t virtual_size = little_u32(section + PE_SECTION_VIRTUAL_SIZE);
        uint32_t raw_size = little_u32(section + PE_SECTION_RAW_SIZE);
        uint32_t raw_offset = little_u32(section + PE_SECTION_RAW_OFFSET);
        uint64_t map_base = virtual_size ? virtual_size : raw_size;
        uint64_t map_size = (map_base + align_mask) & ~align_mask;
        if (!map_size)
            continue;
        if (map_size > (uint64_t)INT64_MAX - (MEMORY_PAGE_SIZE - 1) - total_size) {
            free(slices);
            return RUNTIME_STATUS_INVALID_ARGUMENT;
        }
        uint64_t file_start = (uint64_t)raw_offset & ~(uint64_t)PE_SECTOR_ALIGN;
        uint64_t file_size = ((uint64_t)raw_size + ((uint64_t)raw_offset & PE_SECTOR_ALIGN) +
                              PE_SECTOR_ALIGN) & ~(uint64_t)PE_SECTOR_ALIGN;
        if (file_size > map_size)
            file_size = map_size;
        slices[written++] = (MemoryImageSharedSlice){
            .shared_offset = total_size,
            .file_offset = file_start,
            .file_size = (raw_offset && file_size) ? (size_t)file_size : 0
        };
        total_size += map_size;
    }
    if (!total_size) {
        free(slices);
        return RUNTIME_STATUS_OK;
    }
    shared->total_size = total_size;
    shared->count = written;
    shared->slices = slices;
    return RUNTIME_STATUS_OK;
}

RuntimeStatus memory_image_read_version(int descriptor, MemoryImageInfo *out_image, uint8_t **version,
                                        uint32_t *version_size, MemoryImageSharedSections *shared)
{
    if (descriptor < 0 || !out_image)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    if (shared)
        *shared = (MemoryImageSharedSections){0};
    struct stat status;
    if (fstat(descriptor, &status))
        return RUNTIME_STATUS_IO_ERROR;
    if (!S_ISREG(status.st_mode) || status.st_size < PE_DOS_SIZE)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    ImageHeaders headers = {.descriptor = descriptor, .file_size = (uint64_t)status.st_size};
    uint8_t dos[PE_DOS_SIZE];
    RuntimeStatus result = read_image_bytes(&headers, 0, dos, sizeof(dos));
    if (result != RUNTIME_STATUS_OK)
        return result;
    uint32_t nt_offset = little_u32(dos + PE_NT_POINTER);
    if (little_u16(dos) != PE_DOS_MAGIC || nt_offset < PE_DOS_SIZE)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    MemoryImageInfo image = {0};
    result = read_nt_headers(&headers, nt_offset, &image);
    if (result == RUNTIME_STATUS_OK) {
        read_wine_signature(&headers, nt_offset, &image);
        if (shared)
            result = read_shared_sections(&headers, image.alignment, shared);
        if (result == RUNTIME_STATUS_OK && version) {
            *version = NULL;
            *version_size = 0;
            result = read_version_resource(&headers, &image, version, version_size);
        }
        if (result != RUNTIME_STATUS_OK && shared) {
            free(shared->slices);
            *shared = (MemoryImageSharedSections){0};
        }
    }
    free(headers.optional);
    if (result == RUNTIME_STATUS_OK)
        *out_image = image;
    return result;
}

RuntimeStatus memory_image_read(int descriptor, MemoryImageInfo *out_image)
{
    return memory_image_read_version(descriptor, out_image, NULL, NULL, NULL);
}
