#include <stddef.h>
#include <stdint.h>

#include <iat_patch.h>
#include "patch_diagnostics.h"

/*
 * These callbacks report Windows app suspension and constrained-state changes.
 * The loader has no equivalent lifecycle events, so registration is recorded but
 * callbacks are never invoked. Returning a stable token lets startup continue;
 * this does not emulate suspend/resume behavior.
 */
struct app_notification_registration {
    void(PE_MS_ABI *callback)(uint8_t state, void *context);
    void *context;
    int active;
};

static struct app_notification_registration app_state_registration;
static struct app_notification_registration app_constrained_registration;

static uint32_t register_notification(struct app_notification_registration *record,
                                      void(PE_MS_ABI *callback)(uint8_t, void *),
                                      void *context,
                                      void **registration)
{
    if (callback == NULL || registration == NULL)
        PATCH_RETURN_ERROR(87);

    record->callback = callback;
    record->context = context;
    record->active = 1;
    *registration = record;

    return 0;
}

static void unregister_notification(struct app_notification_registration *record, void *registration)
{
    if (registration == record)
        record->active = 0;
}

static uint32_t PE_MS_ABI RegisterAppStateChangeNotification(void(PE_MS_ABI *callback)(uint8_t, void *), void *context, void **registration)
{
    return register_notification(&app_state_registration, callback, context, registration);
}

static void PE_MS_ABI UnregisterAppStateChangeNotification(void *registration)
{
    unregister_notification(&app_state_registration, registration);
}

static uint32_t PE_MS_ABI RegisterAppConstrainedChangeNotification(void(PE_MS_ABI *callback)(uint8_t, void *), void *context, void **registration)
{
    return register_notification(&app_constrained_registration, callback, context, registration);
}

static void PE_MS_ABI UnregisterAppConstrainedChangeNotification(void *registration)
{
    unregister_notification(&app_constrained_registration, registration);
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-core-psm-appnotify-l1-1-0.dll", "RegisterAppStateChangeNotification", RegisterAppStateChangeNotification, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-psm-appnotify-l1-1-0.dll", "UnregisterAppStateChangeNotification", UnregisterAppStateChangeNotification, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-psm-appnotify-l1-1-1.dll", "RegisterAppConstrainedChangeNotification", RegisterAppConstrainedChangeNotification, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-psm-appnotify-l1-1-1.dll", "UnregisterAppConstrainedChangeNotification", UnregisterAppConstrainedChangeNotification, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
