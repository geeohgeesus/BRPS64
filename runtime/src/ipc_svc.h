#ifndef SAR_IPC_SVC_H
#define SAR_IPC_SVC_H

#include <stddef.h>
#include <stdint.h>

/* One service call. ipc_hle fills the inputs and turns children and copy
 * handles into domain objects or moved handles after ipc_svc_call. */
typedef struct IpcCall {
    const char *svc;
    uint32_t session;
    uint32_t cmd;
    uint32_t result;
    const uint8_t *in;
    size_t in_n;
    uint64_t x_addr, x_sz, a_addr, a_sz, a2_addr, a2_sz, b_addr, b_sz, w_addr, w_sz, c_addr, c_sz;
    uint64_t b2_addr, b2_sz, c2_addr, c2_sz;
    uint8_t raw[0x80];
    size_t raw_n;
    uint32_t copy_h[4];
    int ncopy;
    uint32_t move_h[4];
    int nmove;
    uint32_t in_copy[4];
    uint32_t in_move[4];
    int nin_copy, nin_move;
    char child[4][48];
    int nchild;
    int ok;
} IpcCall;

int ipc_svc_known(const char *name);
void ipc_svc_call(IpcCall *c);
void ipc_svc_resource_change(const char *name, int change);

#endif
