// SPDX-License-Identifier: GPL-2.0-only
#include "nvmeadm.h"

/* Where a feature's value lives. */
enum feature_scope
{
    FEATURE_SCOPE_CONTROLLER, /* one value for the whole controller */
    FEATURE_SCOPE_NAMESPACE,  /* one value per namespace */
};

/**
 * typedef feature_supported_fn - Whether Identify Controller advertises a feature.
 * @ctrl: Identify Controller data.
 *
 * Return: TRUE if the controller implements the feature.
 */
typedef BOOL (*feature_supported_fn)(const struct nvme_id_ctrl *ctrl);

/**
 * typedef feature_print_fn - Print a feature that returns a data structure.
 * @label: name printed in front of the value.
 * @value: completion Dword 0.
 * @data: the data structure the drive returned.
 */
typedef void (*feature_print_fn)(CONST_STRPTR label, ULONG value, const UBYTE *data);

/* One feature that get-feature reports. */
struct feature_entry
{
    UBYTE fid;                      /* Feature Identifier */
    UBYTE scope;                    /* enum feature_scope */
    CONST_STRPTR label;             /* name printed in front of the value */
    feature_supported_fn supported; /* NULL if no Identify field advertises it */
    UWORD data_size;                /* bytes it returns in a data buffer, 0 for none */
    feature_print_fn print;         /* its printer if data_size is set, else NULL */
};

/* Layouts of the two data structures get-feature reads. */
enum
{
    TIMESTAMP_DATA_SIZE = 8,           /* Timestamp: 48-bit milliseconds + attributes */
    TIMESTAMP_ATTRIBUTES = 6,          /* byte holding Synch and Timestamp Origin */
    TIMESTAMP_SYNCH = 0x01,            /* the clock may have stopped since it was set */
    TIMESTAMP_ORIGIN_SHIFT = 1,        /* Timestamp Origin, bits 3:1 */
    TIMESTAMP_ORIGIN_MASK = 0x07,
    TIMESTAMP_ORIGIN_RESET = 0,        /* zeroed by the last controller reset */
    TIMESTAMP_ORIGIN_HOST = 1,         /* set by the host with Set Features */
    HOST_MEMORY_DATA_SIZE = 4096,      /* Host Memory Buffer Attributes data structure */
    HOST_MEMORY_HSIZE = 0,             /* offset: buffer size, in memory pages */
    HOST_MEMORY_HMDLEC = 12,           /* offset: descriptor list entry count */
    HOST_MEMORY_ENABLED = 0x01,        /* Dword 0: EHM, the buffer is in use */
    NVME_DEVICE_PAGE_SIZE = 4096,      /* the memory page size (CC.MPS) nvme.device sets */
    BYTES_PER_KIB = 1024,
};

/**
 * write_cache_supported() - Volatile Write Cache: only with a write cache present.
 * @ctrl: Identify Controller data.
 *
 * Return: TRUE if VWC says a volatile write cache is present.
 */
static BOOL write_cache_supported(const struct nvme_id_ctrl *ctrl)
{
    return (ctrl->vwc & NVME_CTRL_VWC_PRESENT) != 0;
}

/**
 * host_memory_supported() - Host Memory Buffer: only when the drive asks for one.
 * @ctrl: Identify Controller data.
 *
 * Return: TRUE if HMPRE, the preferred buffer size, is not 0.
 */
static BOOL host_memory_supported(const struct nvme_id_ctrl *ctrl)
{
    return read_le32((const UBYTE *)&ctrl->hmpre) != 0;
}

/**
 * timestamp_supported() - Timestamp: an optional feature ONCS lists.
 * @ctrl: Identify Controller data.
 *
 * Return: TRUE if the ONCS Timestamp bit is set.
 */
static BOOL timestamp_supported(const struct nvme_id_ctrl *ctrl)
{
    return (read_le16((const UBYTE *)&ctrl->oncs) & NVME_CTRL_ONCS_TIMESTAMP) != 0;
}

/**
 * keep_alive_supported() - Keep Alive Timer: meant for NVMe over Fabrics.
 * @ctrl: Identify Controller data.
 *
 * PCIe drives seldom have it.
 *
 * Return: TRUE if KAS, the Keep Alive granularity, is not 0.
 */
static BOOL keep_alive_supported(const struct nvme_id_ctrl *ctrl)
{
    return read_le16((const UBYTE *)&ctrl->kas) != 0;
}

/**
 * non_operational_supported() - Non-Operational Power State Config.
 * @ctrl: Identify Controller data.
 *
 * Return: TRUE if CTRATT says the controller has the permissive mode it configures.
 */
static BOOL non_operational_supported(const struct nvme_id_ctrl *ctrl)
{
    return (read_le32((const UBYTE *)&ctrl->ctratt) & NVME_CTRL_CTRATT_NON_OP_PSP) != 0;
}

/**
 * print_timestamp() - Print the Timestamp data structure.
 * @label: name printed in front of the value.
 * @value: completion Dword 0 (unused: the value comes in the data structure).
 * @data: the Timestamp data structure.
 */
static void print_timestamp(CONST_STRPTR label, ULONG value, const UBYTE *data)
{
    (void)value;
    unsigned long long milliseconds = (unsigned long long)read_le16(data + 4) << 32 | read_le32(data);
    char text[24];
    format_u64_decimal(milliseconds, text, sizeof(text));

    UBYTE attributes = data[TIMESTAMP_ATTRIBUTES];
    UBYTE origin = (attributes >> TIMESTAMP_ORIGIN_SHIFT) & TIMESTAMP_ORIGIN_MASK;
    /* The origin as the drive reports it: some drives say "reset" for a value the host set. */
    CONST_STRPTR meaning = (CONST_STRPTR) "ms, origin reserved";
    if (origin == TIMESTAMP_ORIGIN_RESET)
        meaning = (CONST_STRPTR) "ms, origin: controller reset";
    else if (origin == TIMESTAMP_ORIGIN_HOST)
        meaning = (CONST_STRPTR) "ms since 1970, origin: Set Features";
    Printf((CONST_STRPTR) "%-24s %s %s%s\n", (ULONG)label, (ULONG)text, (ULONG)meaning,
           (ULONG)(((attributes & TIMESTAMP_SYNCH) != 0) ? ", may have stopped" : ""));
}

/**
 * print_host_memory() - Print the Host Memory Buffer feature and its attributes.
 * @label: name printed in front of the value.
 * @value: completion Dword 0, whose EHM bit says whether the buffer is in use.
 * @data: the Host Memory Buffer Attributes data structure.
 */
static void print_host_memory(CONST_STRPTR label, ULONG value, const UBYTE *data)
{
    if ((value & HOST_MEMORY_ENABLED) == 0)
    {
        Printf((CONST_STRPTR) "%-24s 0x%08lx  disabled\n", (ULONG)label, value);
        return;
    }

    ULONG kibibytes = read_le32(data + HOST_MEMORY_HSIZE) * (NVME_DEVICE_PAGE_SIZE / BYTES_PER_KIB);
    Printf((CONST_STRPTR) "%-24s 0x%08lx  enabled, %lu KiB in %lu descriptor(s)\n", (ULONG)label, value,
           kibibytes, read_le32(data + HOST_MEMORY_HMDLEC));
}

/**
 * get_feature() - Read one feature's current value.
 * @session: open session.
 * @fid: Feature Identifier.
 * @nsid: the namespace the value belongs to, 0 for the controller.
 * @data: buffer for a feature that returns a data structure, else NULL.
 * @dataSize: its size, else 0.
 * @value: receives the value (completion Dword 0).
 *
 * A feature that returns a data structure must be given a buffer for it: without one the
 * drive still writes it, to bus address 0.
 *
 * Return: 0, or the NVMe status code the drive refused it with.
 */
static BYTE get_feature(struct nvmeadm_session *session, UBYTE fid, ULONG nsid, UBYTE *data, ULONG dataSize,
                        ULONG *value)
{
    struct NVMePassthruCmd cmd;
    nvmeadm_build_get_features(&cmd, nsid, fid, 0, data, dataSize);
    BYTE status = nvmeadm_admin_passthru(session, &cmd, NULL);
    *value = cmd.pt_Result;
    return status;
}

/**
 * get_namespace_feature() - Read a feature that is kept per namespace.
 * @session: open session; its unit gives the namespace.
 * @fid: Feature Identifier.
 * @data: buffer for a data structure, else NULL.
 * @dataSize: its size, else 0.
 * @value: receives the value.
 *
 * Asked for the unit's namespace: asked for namespace 0, a drive refuses it with Invalid
 * Namespace or Format. Older drives keep the value for the whole controller and may refuse
 * a namespace ID, so namespace 0 is tried next.
 *
 * Return: 0, or the status the namespace's request was refused with.
 */
static BYTE get_namespace_feature(struct nvmeadm_session *session, UBYTE fid, UBYTE *data, ULONG dataSize,
                                  ULONG *value)
{
    BYTE status = get_feature(session, fid, session->info.nui_Nsid, data, dataSize, value);
    if (status == 0)
        return 0;

    ULONG controllerValue = 0;
    if (get_feature(session, fid, 0, data, dataSize, &controllerValue) != 0)
        return status;
    *value = controllerValue;
    return 0;
}

/**
 * report_feature() - Print one feature's value, or why there is none.
 * @session: open session.
 * @feature: the feature.
 * @ctrl: Identify Controller data, or NULL if it could not be read (then every feature is
 *        asked).
 */
static void report_feature(struct nvmeadm_session *session, const struct feature_entry *feature,
                           const struct nvme_id_ctrl *ctrl)
{
    if (ctrl != NULL && feature->supported != NULL && !feature->supported(ctrl))
    {
        Printf((CONST_STRPTR) "%-24s not supported\n", (ULONG)feature->label);
        return;
    }

    UBYTE *data = NULL;
    if (feature->data_size != 0)
    {
        data = (UBYTE *)nvmeadm_alloc_clear(feature->data_size);
        if (data == NULL)
            return;
    }

    ULONG value = 0;
    BYTE status = (feature->scope == FEATURE_SCOPE_NAMESPACE)
                      ? get_namespace_feature(session, feature->fid, data, feature->data_size, &value)
                      : get_feature(session, feature->fid, 0, data, feature->data_size, &value);
    /* Invalid Field in Command is how a controller answers a Feature Identifier it does not
     * support (Base 2.1, 4.4). Get Features has no command-specific status codes, so the
     * status byte alone tells. Needed for features no Identify field advertises, such as
     * Sanitize Config. */
    if (status == NVME_SC_INVALID_FIELD)
        Printf((CONST_STRPTR) "%-24s not supported\n", (ULONG)feature->label);
    else if (status != 0)
        Printf((CONST_STRPTR) "%-24s failed: status=0x%02lx result=0x%08lx\n", (ULONG)feature->label,
               (ULONG)(UBYTE)status, value);
    else if (feature->print != NULL)
        feature->print(feature->label, value, data);
    else
        print_feature_value(feature->label, feature->fid, value);

    if (data != NULL)
        FreeMem(data, feature->data_size);
}

int run_get_feature(void)
{
    static const struct feature_entry features[] = {
        { NVME_FEAT_POWER_MGMT, FEATURE_SCOPE_CONTROLLER, (CONST_STRPTR) "Power Management:", NULL, 0, NULL },
        { NVME_FEAT_TEMP_THRESH, FEATURE_SCOPE_CONTROLLER, (CONST_STRPTR) "Temperature Threshold:", NULL, 0, NULL },
        { NVME_FEAT_ERR_RECOVERY, FEATURE_SCOPE_NAMESPACE, (CONST_STRPTR) "Error Recovery:", NULL, 0, NULL },
        { NVME_FEAT_VOLATILE_WC, FEATURE_SCOPE_CONTROLLER, (CONST_STRPTR) "Volatile Write Cache:", write_cache_supported, 0, NULL },
        { NVME_FEAT_NUM_QUEUES, FEATURE_SCOPE_CONTROLLER, (CONST_STRPTR) "Number of Queues:", NULL, 0, NULL },
        { NVME_FEAT_IRQ_COALESCE, FEATURE_SCOPE_CONTROLLER, (CONST_STRPTR) "IRQ Coalescing:", NULL, 0, NULL },
        { NVME_FEAT_ASYNC_EVENT, FEATURE_SCOPE_CONTROLLER, (CONST_STRPTR) "Async Event Config:", NULL, 0, NULL },
        { NVME_FEAT_HOST_MEM_BUF, FEATURE_SCOPE_CONTROLLER, (CONST_STRPTR) "Host Memory Buffer:", host_memory_supported, HOST_MEMORY_DATA_SIZE, print_host_memory },
        { NVME_FEAT_TIMESTAMP, FEATURE_SCOPE_CONTROLLER, (CONST_STRPTR) "Timestamp:", timestamp_supported, TIMESTAMP_DATA_SIZE, print_timestamp },
        { NVME_FEAT_KATO, FEATURE_SCOPE_CONTROLLER, (CONST_STRPTR) "Keep Alive Timeout:", keep_alive_supported, 0, NULL },
        { NVME_FEAT_SANITIZE, FEATURE_SCOPE_CONTROLLER, (CONST_STRPTR) "Sanitize Config:", NULL, 0, NULL },
        { NVME_FEAT_NOPSC, FEATURE_SCOPE_CONTROLLER, (CONST_STRPTR) "Non-Operational PS:", non_operational_supported, 0, NULL },
    };
    struct nvmeadm_session session;
    if (!nvmeadm_open_cli_session(&session))
        return RETURN_FAIL;

    /* Identify Controller says which optional features the drive has; without it, every
     * feature is asked and a missing one shows as failed. */
    struct nvme_id_ctrl *ctrl = (struct nvme_id_ctrl *)nvmeadm_alloc_clear(sizeof(*ctrl));
    if (ctrl != NULL &&
        !nvmeadm_fetch_identify(&session, (CONST_STRPTR) "Identify Controller", 0, NVME_ID_CNS_CTRL, ctrl,
                                sizeof(*ctrl)))
    {
        FreeMem(ctrl, sizeof(*ctrl));
        ctrl = NULL;
    }

    Printf((CONST_STRPTR) "Get Features (unit %lu, namespace %lu)\n", session.info.nui_UnitNumber,
           session.info.nui_Nsid);
    for (ULONG i = 0; i < (ULONG)(sizeof(features) / sizeof(features[0])); i++)
        report_feature(&session, &features[i], ctrl);

    if (ctrl != NULL)
        FreeMem(ctrl, sizeof(*ctrl));
    nvmeadm_close(&session);
    return RETURN_OK;
}
