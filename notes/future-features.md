The first goal is to match the XBox version's funcationality 1:1 for single player play. Obviously we won't be able to connect to Xbox Live so any online functionality will need to be modified.

Planned future features:
- High resolution support
- widescreen support
- high frame rate support (likely interpolated since we probably don't want to mess with the internal game clock)
- Text entry without a keyboard: use the system's own keyboard, not one of ours. On Android, RmlUi's SDL
  backend already opens it (ActivateKeyboard -> SDL_StartTextInput). On Steam, Steam's keyboard. Only a
  Windows PC with a controller and no Steam is left; an on-screen keyboard of our own only if that matters.
- Pause in offline mode: done (pass 76), Settings > Pause in this menu
- Export a save to a zip file or a cloud service (related: "Save folder" in `plan.md`, which already plans importing
  and exporting single characters)
- Change a character's section ID

Two versions, eventually (idea, 2026-12-14):
- Pure: as close to 1:1 with the Xbox version as possible, including its bugs
- Enhanced: optional fixes and features, including the ones above
- One program: each enhancement is its own switch, off by default, so the default settings are pure
- Pure stays compatible with existing private servers; enhanced can go beyond what they support
- Mark each switch as local (picture, sound, controls: safe on any server) or shared (anything other players or the
  server must agree on: only where everyone has it)

Original bugs to fix in the enhanced version (confirmed on a real Xbox):
- Monest: where its legs are in front of its sac, the edges of the holes show the ground instead of the sac
