#include "music_intent.h"

#include <string.h>

#include "app_util.h"

/* Keyword tables are matched in this order: transport first, then play. */
static const char *const k_next_kw[] = {
    "下一首", "下一曲", "下一首歌", "下首歌", "切歌", "换一首", "换首歌", "换一首歌", "下首",
};
static const char *const k_prev_kw[] = {
    "上一首", "上一曲", "上一首歌", "前一首", "前一首歌",
};
static const char *const k_stop_kw[] = {
    "停止播放", "停止音乐", "停止放歌", "关闭音乐", "关掉音乐", "别放了", "不要放了", "退出播放", "别唱了",
};
static const char *const k_pause_kw[] = {
    "暂停", "停一下音乐", "音乐停一下",
};
static const char *const k_resume_kw[] = {
    "继续播放", "继续放", "继续听", "接着放", "接着播", "恢复播放", "重新播放",
};
static const char *const k_play_kw[] = {
    "播放一首", "播放首", "播放一下", "播放音乐", "播放歌曲", "播放歌", "播放",
    "放一首", "放一首歌", "放首歌", "放首", "放音乐", "放点音乐", "放歌曲", "放点歌", "放歌", "放一下",
    "来一首", "来首歌", "来首", "来点音乐", "来点歌", "来歌",
    "听一下音乐", "听音乐", "听一首", "听首歌", "听歌", "听",
    "放",
};

/* Remainders that just mean "play some music" rather than naming a song. */
static const char *const k_generic_rest[] = {
    "", "音乐", "歌", "歌曲", "歌儿", "首歌", "点音乐", "点歌", "一下", "一些", "点", "些",
    "音乐吧", "歌吧", "歌曲吧", "歌听", "音乐听", "歌曲听", "首", "一首",
};
static const char *const k_lead_filler[] = {" ", "　", "一下", "一首", "首", "点", "些", "的"};
static const char *const k_tail_filler[] = {"吧", "啊", "呀", "呢", "嘛", "。", "！", "!", "，", ",", "？", "?", " ", "　"};

static bool is_generic_song_word(const char *s)
{
    for (size_t i = 0; i < ARRAY_LEN(k_generic_rest); ++i) {
        if (strcmp(s, k_generic_rest[i]) == 0) {
            return true;
        }
    }
    return false;
}

/* Strips leading filler words ("一首", "点", "的") and trailing particles
 * ("吧", "啊", punctuation) from the requested song title. */
static void trim_song_remainder(char *s)
{
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 0; i < ARRAY_LEN(k_lead_filler); ++i) {
            size_t len = strlen(k_lead_filler[i]);
            if (strncmp(s, k_lead_filler[i], len) == 0) {
                memmove(s, s + len, strlen(s + len) + 1);
                changed = true;
            }
        }
    }
    changed = true;
    while (changed && s[0] != '\0') {
        changed = false;
        size_t total = strlen(s);
        for (size_t i = 0; i < ARRAY_LEN(k_tail_filler); ++i) {
            size_t len = strlen(k_tail_filler[i]);
            if (total >= len && strcmp(s + total - len, k_tail_filler[i]) == 0) {
                s[total - len] = '\0';
                changed = true;
                break;
            }
        }
    }
}

/* Finds the play keyword that appears earliest (longest on ties). */
static const char *find_play_keyword(const char *text, size_t *out_len, const char **out_pos)
{
    const char *best = NULL;
    const char *best_pos = NULL;
    size_t best_len = 0;
    for (size_t i = 0; i < ARRAY_LEN(k_play_kw); ++i) {
        const char *p = strstr(text, k_play_kw[i]);
        if (p == NULL) {
            continue;
        }
        size_t len = strlen(k_play_kw[i]);
        if (best_pos == NULL || p < best_pos || (p == best_pos && len > best_len)) {
            best = k_play_kw[i];
            best_pos = p;
            best_len = len;
        }
    }
    *out_len = best_len;
    *out_pos = best_pos;
    return best;
}

music_intent_t music_intent_parse(const char *text, char *song_out, size_t song_size)
{
    if (song_out != NULL && song_size > 0) {
        song_out[0] = '\0';
    }
    if (text == NULL || !music_player_has_tracks()) {
        return MUSIC_INTENT_NONE;
    }

    if (str_contains_any(text, k_next_kw, ARRAY_LEN(k_next_kw))) {
        return MUSIC_INTENT_NEXT;
    }
    if (str_contains_any(text, k_prev_kw, ARRAY_LEN(k_prev_kw))) {
        return MUSIC_INTENT_PREV;
    }
    if (str_contains_any(text, k_stop_kw, ARRAY_LEN(k_stop_kw))) {
        return MUSIC_INTENT_STOP;
    }
    if (str_contains_any(text, k_pause_kw, ARRAY_LEN(k_pause_kw))) {
        return MUSIC_INTENT_PAUSE;
    }
    if (str_contains_any(text, k_resume_kw, ARRAY_LEN(k_resume_kw))) {
        return MUSIC_INTENT_RESUME;
    }

    size_t keyword_len = 0;
    const char *keyword_pos = NULL;
    if (find_play_keyword(text, &keyword_len, &keyword_pos) == NULL) {
        return MUSIC_INTENT_NONE;
    }

    char rest[MUSIC_TRACK_NAME_MAX * 2];
    strlcpy(rest, keyword_pos + keyword_len, sizeof(rest));
    trim_song_remainder(rest);

    if (is_generic_song_word(rest)) {
        return MUSIC_INTENT_PLAY;
    }
    if (music_player_find(rest) < 0) {
        return MUSIC_INTENT_NONE; /* not a known song: let the cloud LLM answer */
    }
    if (song_out != NULL && song_size > 0) {
        strlcpy(song_out, rest, song_size);
    }
    return MUSIC_INTENT_PLAY_SONG;
}
