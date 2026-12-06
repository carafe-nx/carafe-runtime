#ifndef CARAFE_REGISTRY_TITLE_INTERNAL_H
#define CARAFE_REGISTRY_TITLE_INTERNAL_H

#include "registry_internal.h"

typedef enum RegistryTitleHive {
    REGISTRY_TITLE_MACHINE,
    REGISTRY_TITLE_USER,
    REGISTRY_TITLE_DEFAULT_USER,
    REGISTRY_TITLE_HIVE_COUNT
} RegistryTitleHive;

typedef struct RegistryTitleStorage RegistryTitleStorage;

RuntimeStatus registry_store_open_title_with_legacy_rollback(const RegistryTitlePaths *paths, const char *legacy_path,
                                                             RegistryStore **out_store);
RuntimeStatus registry_title_read(RegistryTitleStorage *storage, bool bundled, const char *relative,
                                  size_t limit, char **data, size_t *size);
RuntimeStatus registry_title_write(RegistryTitleStorage *storage, const char *relative, const void *data, size_t size);
RuntimeStatus registry_title_remove(RegistryTitleStorage *storage, const char *relative);
RuntimeStatus registry_title_read_legacy_rollback(RegistryTitleStorage *storage, size_t limit,
                                                 char **data, size_t *size);
RuntimeStatus registry_title_remove_legacy_rollback(RegistryTitleStorage *storage);
bool registry_title_hive_loaded(const RegistryTitleStorage *storage, RegistryTitleHive hive);
RuntimeStatus registry_title_apply_package(RegistryTitleStorage *storage, RegistryStore *store);

#endif
