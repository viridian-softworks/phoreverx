/*
 * analog_move.c -- see analog_move.h.
 *
 * update_controllers fills a ControllerInputContext (0x50 bytes) for each of the
 * four ports at 0x006371C4. A port's context is rewritten only on a frame when
 * the port is ready and not held, so the angle and strength are replaced
 * only then too. Its stick angle is
 *     (atan2(x, y) * 65536 * 1/2pi)            with no camera, else
 *     yaw - (atan2(x, y) * 65536 * -1/2pi)     the camera's yaw for that player,
 * each truncated and kept to 16 bits, with x and y the stick as the pad read
 * stores it (y down); the strength is the stick's length, up to 1.
 */
#include "analog_move.h"

#include <math.h>
#include "platform/xbox_winnt.h"     /* LONG, Interlocked* */
#include "platform/win32_compat.h"  /* POSIX version of it */
#include "gen/recomp_types.h"

#define PORTS           4
#define PAD_HANDLES     0x0059690Cu /* XInput handle of each port, stride 0x68 */
#define PAD_HANDLE_SIZE 0x68u
#define PAD_SLOTS       0x00596A90u /* -> the pad read's slot of each port, stride 0x34 */
#define PAD_SLOT_SIZE   0x34u
#define CTX_SLOT        0x00637188u /* each context's slot */
#define CTX_READY       0x0063719Cu /* 1: the port is ready */
#define CTX_HELD        0x006371B0u /* 0, or the context is left as it is */
#define CTX_BASE        0x006371C4u
#define CTX_SIZE        0x50u
#define CTX_ANGLE       0x1Cu       /* s32, 0..0xFFFF */
#define CTX_MAGNITUDE   0x24u       /* float, 0..1 */
#define CAMERA          0x007251E4u /* -> the camera, or 0 */
#define CAMERA_YAW      0x94u       /* s32 per player */
#define ONE_CAMERA      0x0053C5F8u /* 1: every player has the first player's yaw */
#define ANGLE_SCALE     0x00491E58u /* double 65536 */
#define TURN            0x00491E50u /* double 1/2pi */
#define TURN_CAMERA     0x00491E60u /* double -1/2pi */
#define RUNNING         0x0053C53Cu /* 0: update_controllers does nothing */

/* A round dead zone, XInput's recommended one for the left stick. */
#define DEAD_ZONE (7849.0 / 32767.0)

static volatile LONG s_on;
static int16_t s_lx[PORTS], s_ly[PORTS];   /* the sticks as last read, per port */
static int16_t s_rx[PORTS], s_ry[PORTS];
static int s_rewrite[PORTS];               /* this update_controllers fills the context */

void analog_move_enable(int on)
{
    InterlockedExchange(&s_on, on != 0);
}

void analog_move_read(uint32_t handle, uint32_t state, uint32_t result)
{
    int port;

    for (port = 0; port < PORTS; port++)
        if (MEM32(PAD_HANDLES + port * PAD_HANDLE_SIZE) == handle) {
            /* XINPUT_STATE: dwPacketNumber, wButtons, 8 analog buttons, then the sticks */
            s_lx[port] = result ? 0 : SMEM16(state + 0x0E);
            s_ly[port] = result ? 0 : SMEM16(state + 0x10);
            s_rx[port] = result ? 0 : SMEM16(state + 0x12);
            s_ry[port] = result ? 0 : SMEM16(state + 0x14);
            return;
        }
}

void analog_move_before_update(void)
{
    int i;

    for (i = 0; i < PORTS; i++)
        s_rewrite[i] = MEM32(RUNNING) && MEM32(CTX_READY + 4 * i) == 1 && MEM32(CTX_HELD + 4 * i) == 0;
}

static void rewrite(int i, int port)
{
    const uint32_t ctx = CTX_BASE + i * CTX_SIZE, camera = MEM32(CAMERA);
    double x = s_lx[port], y = -(double)s_ly[port];
    const double r = sqrt(x * x + y * y) / 32767.0;
    double magnitude, a;
    int32_t angle;

    if (r < DEAD_ZONE) {
        x = y = 0.0;
        magnitude = 0.0;
    } else
        magnitude = r >= 1.0 ? 1.0 : (r - DEAD_ZONE) / (1.0 - DEAD_ZONE);
    a = atan2(x, y) * MEMD(ANGLE_SCALE);
    if (!camera)
        angle = (int32_t)(a * MEMD(TURN));
    else {
        const uint32_t yaw = camera + CAMERA_YAW + (MEM32(ONE_CAMERA) == 1 ? 0u : 4u * i);
        angle = SMEM32(yaw) - (int32_t)(a * MEMD(TURN_CAMERA));
    }
    MEM32(ctx + CTX_ANGLE) = (uint32_t)angle & 0xFFFFu;
    MEMF(ctx + CTX_MAGNITUDE) = (float)magnitude;
}

/* The port whose pad context i reads, or -1. */
static int context_port(int i)
{
    const uint32_t slot = MEM32(CTX_SLOT + 4 * i), slots = MEM32(PAD_SLOTS);
    const uint32_t port = (slot - slots) / PAD_SLOT_SIZE;

    return slot >= slots && port < PORTS && (slot - slots) % PAD_SLOT_SIZE == 0 ? (int)port : -1;
}

void analog_move_after_update(void)
{
    int i, port;

    if (!InterlockedCompareExchange(&s_on, 0, 0))
        return;
    for (i = 0; i < PORTS; i++)
        if (s_rewrite[i] && (port = context_port(i)) >= 0)
            rewrite(i, port);
}

double analog_move_right_x(int context)
{
    const int port = context >= 0 && context < PORTS ? context_port(context) : -1;
    double x, y, r;

    if (port < 0)
        return 0.0;
    x = s_rx[port] / 32767.0;
    y = s_ry[port] / 32767.0;
    r = sqrt(x * x + y * y);
    if (r < DEAD_ZONE)
        return 0.0;
    x /= r;                                     /* the direction, times the strength past the dead zone */
    return x * (r >= 1.0 ? 1.0 : (r - DEAD_ZONE) / (1.0 - DEAD_ZONE));
}
