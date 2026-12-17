// SPDX-License-Identifier: Apache-2.0
/* Native management is serialized with launch, shutdown and file installs.
 * Only the job pointer travels through the existing runtime command queue. */
typedef struct {
    char identity[PXA_HOST_PACKAGE_ID_MAX];
    uint64_t epoch, revision;
    pxa_host_app_action_t action;
    size_t index;
    bool permission, granted, current;
    pxa_host_completion_fn completion;
    void *context;
} management_job_t;

static bool management_match(const pxa_esp_package_record_t *record, void *context) {
    management_job_t *job = context;
    if (strcmp(record->id, job->identity)) return true;
    job->current = !record->ambiguous && job->epoch == record->mount_epoch &&
                   job->revision == record->metadata_revision;
    return false;
}

static void management_execute(management_job_t *job) {
    pxa_status_t status = PXA_STATUS_BUSY;
    if (!g_host.cooperative_active && !g_host.shutdown_complete && !g_native_move &&
        !g_native_file && !g_store_install && !g_store_uninstall.prompt_id &&
        !g_host.activation.active_identity[0] && !g_host.graceful_stop_active &&
        !g_host.deferred_launch_identity[0] && !pxa_esp_ime_active()) {
        (void)pxa_esp_package_store_visit(PXA_ESP_PACKAGE_VIEW_MANAGED, management_match, job);
        if (!job->current) {
            status = PXA_STATUS_BAD_STATE;
        } else if (job->permission) {
            status = pxa_esp_package_store_set_permission(job->identity, job->index, job->granted)
                     ? PXA_STATUS_OK : PXA_STATUS_IO_ERROR;
            if (status == PXA_STATUS_OK) pxa_host_notify_catalog_changed();
        } else {
            status = pxa_host_manage_app(job->action, job->identity)
                     ? PXA_STATUS_OK : PXA_STATUS_IO_ERROR;
        }
    }
    job->completion(job->context, status);
    free(job);
}

pxa_status_t pxa_host_submit_management(const pxa_host_package_info_t *package,
    pxa_host_app_action_t action, const size_t *permission, bool granted,
    pxa_host_completion_fn completion, void *context) {
    if (!package || !completion || !memchr(package->id, 0, sizeof(package->id)) ||
        !pxa_package_identity_text_valid(package->id) || package->ambiguous ||
        (permission && *permission >= package->permission_count) ||
        (!permission && (action < PXA_HOST_APP_ACTION_UNINSTALL ||
                         action > PXA_HOST_APP_ACTION_ARCHIVE)))
        return PXA_STATUS_INVALID_ARGUMENT;
    if (!g_host.initialized) return PXA_STATUS_UNAVAILABLE;
    management_job_t *job = calloc(1, sizeof(*job));
    if (!job) return PXA_STATUS_RESOURCE_LIMIT;
    strcpy(job->identity, package->id);
    job->epoch = package->mount_epoch;
    job->revision = package->metadata_revision;
    job->action = action;
    job->permission = permission != NULL;
    job->index = permission ? *permission : 0;
    job->granted = granted;
    job->completion = completion;
    job->context = context;
    pxa_esp_host_command_t command = {.type = PXA_ESP_HOST_CMD_MANAGE};
    command.payload.manage = job;
    if (post_command(&command)) return PXA_STATUS_OK;
    free(job);
    return PXA_STATUS_BUSY;
}
