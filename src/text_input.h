/*
 * text_input.h -- typing into PSO's text fields from the host keyboard.
 *
 * Chat goes through PSO's own keyboard support (the emulated USB keyboard,
 * sdk/src/usb/usb_keyboard.c, read by the chat window TWindowKeyBoardHard).
 * PSO reads that keyboard nowhere else, so the on-screen keyboard
 * (TWindowKeyBoardSoft: names, chat shortcuts, ...) gets the text here instead,
 * put into the text it edits the way its own keys put it there.
 *
 * The host calls the functions below from its own thread; the game side runs
 * in the two windows' updates, on the game's thread.
 */
#ifndef PSO_TEXT_INPUT_H
#define PSO_TEXT_INPUT_H

#include <stdint.h>

typedef enum {
    TEXT_NONE,          /* nothing to type into */
    TEXT_CHAT_READY,    /* the chat window could open */
    TEXT_CHAT_OPEN,     /* ...and isn't hidden: it is open, or not yet used */
    TEXT_SOFT,          /* an on-screen keyboard is up */
} TextTarget;

TextTarget text_input_target(void);

/* Open the chat window, as typing a letter into it would. */
void text_input_open_chat(void);

/* The host keyboard is typing into chat, or has stopped: "Say:" shows while it types. */
void text_input_chat_typing(int on);

/* Type a character into chat. Returns 0 for one PSO can't take. */
int text_input_chat_char(unsigned ch);

/* For an on-screen keyboard: type a character, or press one of its keys. */
typedef enum {
    TEXT_KEY_ENTER, TEXT_KEY_ESC, TEXT_KEY_BACKSPACE, TEXT_KEY_DELETE,
    TEXT_KEY_LEFT, TEXT_KEY_RIGHT,
} TextKey;
void text_input_soft_char(unsigned ch);
void text_input_soft_key(TextKey key);

/* For recomp_lookup_manual: the two windows' updates, wrapped. */
typedef void (*text_input_fn)(void);
text_input_fn text_input_lookup(uint32_t xbox_va);

#endif /* PSO_TEXT_INPUT_H */
