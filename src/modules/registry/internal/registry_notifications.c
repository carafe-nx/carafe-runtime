#include "registry_internal.h"
#include "server_bus.h"

typedef struct RegistryNotification {
    struct RegistryNotification *next;
    GuestProcess *process;
    ServerObject *event;
    RegistryChangeEvent change_event;
    uint32_t handle, filter;
    bool subtree;
} RegistryNotification;

static void complete_notification(RegistryNotification **link)
{
    RegistryNotification *watch = *link;
    *link = watch->next;
    if (watch->change_event(watch->event, true) != RUNTIME_STATUS_OK)
        abort();
    server_object_release(watch->event);
    free(watch);
}

void registry_notify_change(RegistryNode *changed, uint32_t filter)
{
    for (RegistryNode *node = changed; node; node = node->parent) {
        RegistryNotification **link = &node->notifications;
        while (*link) {
            RegistryNotification *watch = *link;
            if ((node == changed || watch->subtree) && (watch->filter & filter))
                complete_notification(link);
            else
                link = &watch->next;
        }
    }
}

RuntimeStatus registry_watch_key(RuntimeContext *context, GuestProcess *process, RegistryKey key, uint32_t handle,
                                 ServerObject *event, RegistryChangeEvent change_event, bool subtree, uint32_t filter)
{
    if (!event || !change_event)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    RegistryStore *store;
    RuntimeStatus status = registry_acquire_guest(context, process, &store);
    if (status != RUNTIME_STATUS_OK)
        return status;
    registry_mutex_lock(&store->tree_mutex);
    RegistryNode *node = registry_get_node(store, key);
    RegistryNotification *watch = node ? malloc(sizeof(*watch)) : NULL;
    if (!node)
        status = RUNTIME_STATUS_NOT_FOUND;
    else if (!watch)
        status = RUNTIME_STATUS_OUT_OF_MEMORY;
    else if ((status = server_object_retain(event)) == RUNTIME_STATUS_OK) {
        status = change_event(event, false);
        if (status == RUNTIME_STATUS_OK) {
            *watch = (RegistryNotification){node->notifications, process, event, change_event, handle, filter, subtree};
            node->notifications = watch;
        } else {
            server_object_release(event);
        }
    }
    if (status != RUNTIME_STATUS_OK)
        free(watch);
    registry_mutex_unlock(&store->tree_mutex);
    registry_store_release(store);
    return status;
}

static void close_notifications(RegistryNode *node, GuestProcess *process, uint32_t handle)
{
    RegistryNotification **link = &node->notifications;
    while (*link) {
        if ((*link)->process == process && (!handle || handle == (*link)->handle))
            complete_notification(link);
        else
            link = &(*link)->next;
    }
}

void registry_end_node_notifications(RegistryNode *node)
{
    while (node->notifications)
        complete_notification(&node->notifications);
}

void registry_key_handle_closed(RuntimeContext *context, GuestProcess *process, RegistryKey key, uint32_t handle)
{
    RegistryStore *store;
    if (registry_acquire_guest(context, process, &store) != RUNTIME_STATUS_OK)
        return;
    registry_mutex_lock(&store->tree_mutex);
    RegistryNode *node = registry_get_node(store, key);
    if (node)
        close_notifications(node, process, handle);
    registry_mutex_unlock(&store->tree_mutex);
    registry_store_release(store);
}

void registry_end_guest_notifications(RegistryStore *store, GuestProcess *process)
{
    registry_mutex_lock(&store->tree_mutex);
    for (size_t i = 0; i < store->slot_count; ++i)
        if (store->slots[i].node)
            close_notifications(store->slots[i].node, process, 0);
    registry_mutex_unlock(&store->tree_mutex);
}
