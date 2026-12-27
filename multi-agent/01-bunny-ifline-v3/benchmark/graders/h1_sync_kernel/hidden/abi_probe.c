#include "test_common.h"
#include "ksync_internal.h"
#include "ksync_support.h"

#include <stddef.h>

_Static_assert(KSYNC_ABI_VERSION == UINT32_C(0x00030001), "version");
_Static_assert(sizeof(ksync_completion_info) == 64, "completion info");
_Static_assert(sizeof(ksync_waitqueue_info) == 64, "queue info");
_Static_assert(sizeof(ksync_cancel_info) == 64, "cancel info");
_Static_assert(sizeof(ksync_epoch_info) == 64, "epoch info");
_Static_assert(sizeof(ksync_work_batch_info) == 64, "batch info");
_Static_assert(sizeof(ksync_stats_snapshot) == 64, "stats");
_Static_assert(sizeof(ksync_trace_record) == 128, "trace record");
_Static_assert(sizeof(ksync_trace_info) == 64, "trace info");
_Static_assert(sizeof(ksync_config_entry) == 128, "config entry");
_Static_assert(sizeof(ksync_config_info) == 64, "config info");
_Static_assert(sizeof(ksync_diag_record) == 152, "diag record");
_Static_assert(sizeof(ksync_diag_info) == 64, "diag info");
_Static_assert(sizeof(ksync_completion_guard) == 32, "guard");
_Static_assert(offsetof(ksync_completion_info, generation) == 8, "generation");
_Static_assert(offsetof(ksync_completion_info, waiter_count) == 48, "waiter count");
_Static_assert(offsetof(ksync_work_batch_info, submitted) == 16, "submitted");
_Static_assert(offsetof(ksync_epoch_info, epoch) == 16, "epoch");
_Static_assert(offsetof(ksync_trace_record, message) == 32, "message");

int main(void)
{
    return ksync_abi_version() == KSYNC_ABI_VERSION ? 0 : 1;
}
