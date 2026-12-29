#ifndef BR_GAME_LANGUAGE_H
#define BR_GAME_LANGUAGE_H

#ifdef __cplusplus
extern "C" {
#endif

/* The menu includes one automatic choice. Only a resolved code reaches the game. */
enum { BR_LANG_AUTO = 0, BR_LANG_COUNT = 17 };
typedef struct {
    char code[8];
    const char *label;
    int system_id;
} BrLanguage;
extern const BrLanguage br_languages[BR_LANG_COUNT];

/* Call before starting the game. A missing or invalid selection opens the picker. */
int br_language_load(const char *root, int system_id);
int br_language_select(const char *root, unsigned option, int save);
/* Settings changes are persisted immediately. The running session keeps its locale. */
int br_language_save_next(const char *root, unsigned option);
unsigned br_language_choice(void);
const BrLanguage *br_game_language(void);
const BrLanguage *br_system_language(void);

#ifdef __cplusplus
}
#endif
#endif
