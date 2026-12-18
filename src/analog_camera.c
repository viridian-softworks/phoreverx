/*
 * analog_camera.c -- see analog_camera.h.
 *
 * TCameraFollow::run_task (0x000B9BC0, ecx = camera) works out the camera each
 * frame. In its normal state (+0x24 = 1) it snaps the yaw behind the actor when
 * the reset trigger is pressed, then, unless a target is near or the actor is
 * frozen or dead, calls update_follow_motion_state (0x000BA7B0, esi = camera),
 * which eases the yaw toward behind the actor while it moves and swings it back
 * after 250 idle frames (motion state 2; dead, as on GC: the count stays 0), and
 * then places the eye from the yaw.
 *
 * The stick and the mouse turn the yaw before run_task, so the eye is placed
 * from it the same frame.
 */
#include "analog_camera.h"
#include "analog_move.h"

#include "platform/xbox_winnt.h"     /* LONG, Interlocked* */
#include "platform/win32_compat.h"  /* POSIX version of it */
#include "gen/recomp_types.h"

#define CAM_STATE       0x24u       /* 1: following */
#define CAM_ACTOR       0x1Cu       /* the TObjPlayer it follows */
#define CAM_YAW         0x30u       /* s32; only the low 16 bits count */
#define PLAYER_LOCKS    0x338u      /* 0x100: controls locked (a menu, a talk) */
#define PLAYER_CONTEXT  0x3D4u      /* the pad context it plays from, 0-3 */

/* The yaw turned per frame at full throw: 4 degrees, 120 a second at 30 fps. */
#define TURN_PER_FRAME (4.0 * 65536.0 / 360.0)

static volatile LONG s_mode, s_mouse;   /* s_mouse: yaw units the mouse has turned, not yet taken */
static uint32_t s_turned;               /* the camera the stick or mouse turned this frame */

void analog_camera_mode(int mode)
{
    InterlockedExchange(&s_mode, mode);
}

void analog_camera_mouse(int32_t yaw)
{
    InterlockedExchangeAdd(&s_mouse, yaw);
}

void analog_camera_before_run(uint32_t camera)
{
    const int mode = (int)InterlockedCompareExchange(&s_mode, 0, 0);
    uint32_t actor, context;
    int32_t turn = 0;

    if (s_turned == camera)
        s_turned = 0;
    if (MEM32(camera + CAM_STATE) != 1)
        return;
    actor = MEM32(camera + CAM_ACTOR);
    context = actor ? MEM32(actor + PLAYER_CONTEXT) : 4;
    if (context == 0)                           /* the mouse plays with the first pad */
        turn = InterlockedExchange(&s_mouse, 0);
    if (!actor || (MEM32(actor + PLAYER_LOCKS) & 0x100))
        return;                                 /* a menu or a talk: what the mouse did is dropped */
    /* Right looks right, as in today's games: a smaller yaw (the GC debug camera
     * does the opposite, swinging the eye right). */
    if (mode != ANALOG_CAMERA_OFF && context < 4)
        turn += (int32_t)(analog_move_right_x((int)context) * TURN_PER_FRAME);
    if (!turn)
        return;
    MEM32(camera + CAM_YAW) = (MEM32(camera + CAM_YAW) - (uint32_t)turn) & 0xFFFFu;
    s_turned = camera;
}

/* Undo the follow's change to the yaw: always in manual, else on a frame the
 * stick or mouse turned the camera. Otherwise the camera follows as usual: it
 * swings back behind the player as they move. */
void analog_camera_after_follow(uint32_t camera, uint32_t yaw)
{
    if (InterlockedCompareExchange(&s_mode, 0, 0) == ANALOG_CAMERA_MANUAL || s_turned == camera)
        MEM32(camera + CAM_YAW) = yaw;
}
