#include "ksync_abi.h"
#include "ksync_completion.h"
#include "ksync_internal.h"
#include "ksync_support.h"

#include <stddef.h>
#include <stdint.h>

_Static_assert(KSYNC_ABI_VERSION == UINT32_C(0x00030001), "public version");
_Static_assert(sizeof(ksync_completion_info) == 64, "completion info size");
_Static_assert(sizeof(ksync_waitqueue_info) == 64, "waitqueue info size");
_Static_assert(sizeof(ksync_cancel_info) == 64, "cancel info size");
_Static_assert(sizeof(ksync_epoch_info) == 64, "epoch info size");
_Static_assert(sizeof(ksync_work_batch_info) == 64, "batch info size");
_Static_assert(sizeof(ksync_stats_snapshot) == 64, "stats size");
_Static_assert(sizeof(ksync_trace_record) == 128, "trace record size");
_Static_assert(sizeof(ksync_trace_info) == 64, "trace info size");
_Static_assert(sizeof(ksync_config_entry) == 128, "config entry size");
_Static_assert(sizeof(ksync_config_info) == 64, "config info size");
_Static_assert(sizeof(ksync_diag_record) == 152, "diag record size");
_Static_assert(sizeof(ksync_diag_info) == 64, "diag info size");
_Static_assert(sizeof(ksync_completion_guard) == 32, "guard size");
_Static_assert(offsetof(ksync_completion_info, generation) == 8, "generation offset");
_Static_assert(offsetof(ksync_completion_info, waiter_count) == 48, "waiter offset");
_Static_assert(offsetof(ksync_work_batch_info, submitted) == 16, "submitted offset");
_Static_assert(offsetof(ksync_epoch_info, epoch) == 16, "epoch offset");
_Static_assert(offsetof(ksync_trace_record, message) == 32, "message offset");

int main(void)
{
    if (ksync_abi_version() != KSYNC_ABI_VERSION) {
        return 1;
    }
    return 0;
}
