#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Host address = guest address + guest_host_delta. Zero when the guest window
 * was reserved at its natural base. The lift passes -DRECOMP_MEM_OFFSET=guest_host_delta
 * so SpaceAnimalsRecomp's GPTR() follows the same relocation. */
extern uint64_t guest_host_delta;
#ifdef __cplusplus
}
#endif
