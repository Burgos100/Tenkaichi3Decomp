/* bt3_menu.json: a small JSON reader and validator for the port's options tree.
 *
 * Only what the menu needs: an object with "version" and "screen"; screen is an array of rows;
 * a row has "title", "description", and either "values" (two text/value choices plus "setting")
 * or "items" (its own rows). Nothing is allocated from the heap while parsing: the tree is made
 * in fixed pools, validated whole, then copied into the active tree.
 */
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "menu_json.h"

/* port/src/plat_settings.c: the path of bt3_settings.txt, or NULL when settings are switched off. */
extern const char *Port_SettingsPath(void);

#define MENU_JSON_MAX_FILE 65536
#define MENU_JSON_MAX_DEPTH 32

/* The tree the game uses when the player's file is missing or wrong. It is also the tree the
   release ships as bt3_menu.json; keep the two the same. */
static const char kDefaultMenu[] =
    "{\n"
    "  \"version\": 1,\n"
    "  \"screen\": [\n"
    "    {\n"
    "      \"title\": \"Graphics\",\n"
    "      \"description\": \"Picture and display.\",\n"
    "      \"items\": [\n"
    "        {\n"
    "          \"title\": \"Widescreen\",\n"
    "          \"description\": \"Off keeps 4:3; On uses widescreen.\",\n"
    "          \"setting\": \"widescreen\",\n"
    "          \"apply\": \"widescreen\",\n"
    "          \"values\": [\n"
    "            { \"text\": \"OFF\", \"value\": 0 },\n"
    "            { \"text\": \"ON\", \"value\": 1 }\n"
    "          ]\n"
    "        },\n"
    "        {\n"
    "          \"title\": \"Other\",\n"
    "          \"description\": \"Startup and performance.\",\n"
    "          \"items\": [\n"
    "            {\n"
    "              \"title\": \"No Slowdown\",\n"
    "              \"description\": \"On skips frames when the game lags.\",\n"
    "              \"setting\": \"frame_skip\",\n"
    "              \"apply\": \"frame_skip\",\n"
    "              \"values\": [\n"
    "                { \"text\": \"OFF\", \"value\": 0 },\n"
    "                { \"text\": \"ON\", \"value\": 1 }\n"
    "              ]\n"
    "            },\n"
    "            {\n"
    "              \"title\": \"Skip Logos\",\n"
    "              \"description\": \"Skip the publisher and developer logos.\",\n"
    "              \"setting\": \"skip_logos\",\n"
    "              \"values\": [\n"
    "                { \"text\": \"OFF\", \"value\": 0 },\n"
    "                { \"text\": \"ON\", \"value\": 1 }\n"
    "              ]\n"
    "            },\n"
    "            {\n"
    "              \"title\": \"Skip Intro\",\n"
    "              \"description\": \"Skip the opening movie.\",\n"
    "              \"setting\": \"skip_intro\",\n"
    "              \"values\": [\n"
    "                { \"text\": \"OFF\", \"value\": 0 },\n"
    "                { \"text\": \"ON\", \"value\": 1 }\n"
    "              ]\n"
    "            },\n"
    "            {\n"
    "              \"title\": \"Skip Copyright\",\n"
    "              \"description\": \"Skip the copyright screen.\",\n"
    "              \"setting\": \"skip_copyright\",\n"
    "              \"values\": [\n"
    "                { \"text\": \"OFF\", \"value\": 0 },\n"
    "                { \"text\": \"ON\", \"value\": 1 }\n"
    "              ]\n"
    "            }\n"
    "          ]\n"
    "        }\n"
    "      ]\n"
    "    }\n"
    "  ]\n"
    "}\n";

typedef struct JParse {
    const char *start;
    const char *p;
    const char *end;
    char *why;
    size_t whyLen;
    int depth;
} JParse;

static MenuJsonTree sActive;
static MenuJsonTree sScratch;
static int sHaveActive;
static char sPath[1200];

static void j_error(JParse *j, const char *fmt, ...) {
    int line = 1, col = 1;
    const char *q;
    va_list ap;

    if (j->why != NULL && j->why[0] != '\0') {
        return;
    }
    for (q = j->start; q < j->p && q < j->end; q++) {
        if (*q == '\n') {
            line++;
        }
    }
    for (q = j->p - 1; q >= j->start && *q != '\n'; q--) {
        col++;
    }
    if (j->why != NULL && j->whyLen > 0) {
        size_t used = (size_t)snprintf(j->why, j->whyLen, "line %d, column %d: ", line, col);
        if (used < j->whyLen) {
            va_start(ap, fmt);
            vsnprintf(j->why + used, j->whyLen - used, fmt, ap);
            va_end(ap);
        }
    }
}

static void j_skip(JParse *j) {
    while (j->p < j->end && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r')) {
        j->p++;
    }
}

static int j_expect(JParse *j, char c) {
    j_skip(j);
    if (j->p >= j->end || *j->p != c) {
        j_error(j, "expected '%c'", c);
        return 0;
    }
    j->p++;
    return 1;
}

static int j_hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int j_string(JParse *j, char *out, size_t cap) {
    size_t n = 0;
    int ch;

    j_skip(j);
    if (j->p >= j->end || *j->p != '"') {
        j_error(j, "expected a string");
        return 0;
    }
    j->p++;
    while (j->p < j->end) {
        ch = (unsigned char)*j->p++;
        if (ch == '"') {
            if (out != NULL && cap > 0) {
                out[n] = '\0';
            }
            return 1;
        }
        if (ch == '\\') {
            if (j->p >= j->end) {
                j_error(j, "a string ends in a backslash");
                return 0;
            }
            ch = (unsigned char)*j->p++;
            switch (ch) {
                case '"': ch = '"'; break;
                case '\\': ch = '\\'; break;
                case '/': ch = '/'; break;
                case 'b': ch = '\b'; break;
                case 'f': ch = '\f'; break;
                case 'n': ch = '\n'; break;
                case 'r': ch = '\r'; break;
                case 't': ch = '\t'; break;
                case 'u': {
                    int a, b, c, d;
                    if (j->end - j->p < 4 || (a = j_hex(j->p[0])) < 0 || (b = j_hex(j->p[1])) < 0 ||
                        (c = j_hex(j->p[2])) < 0 || (d = j_hex(j->p[3])) < 0) {
                        j_error(j, "a \\u escape is not four hex digits");
                        return 0;
                    }
                    ch = (a << 12) | (b << 8) | (c << 4) | d;
                    j->p += 4;
                    if (ch > 0x7F) {
                        j_error(j, "only ASCII text is supported");
                        return 0;
                    }
                    break;
                }
                default:
                    j_error(j, "unknown escape \\%c", ch);
                    return 0;
            }
        }
        if (ch < 0x20 || ch >= 0x80) {
            j_error(j, ch < 0x20 ? "a control character is not allowed" : "only ASCII text is supported");
            return 0;
        }
        if (out != NULL && cap > 0) {
            if (n + 1 >= cap) {
                j_error(j, "a string is too long");
                return 0;
            }
            out[n] = (char)ch;
        }
        n++;
    }
    j_error(j, "a string does not end");
    return 0;
}

static int j_int(JParse *j, int *out) {
    int neg = 0;
    long v = 0;

    j_skip(j);
    if (j->p < j->end && *j->p == '-') {
        neg = 1;
        j->p++;
    }
    if (j->p >= j->end || *j->p < '0' || *j->p > '9') {
        j_error(j, "expected a number");
        return 0;
    }
    while (j->p < j->end && *j->p >= '0' && *j->p <= '9') {
        v = v * 10 + (*j->p++ - '0');
        if (v > 1000000) {
            j_error(j, "a number is too large");
            return 0;
        }
    }
    if (j->p < j->end && (*j->p == '.' || *j->p == 'e' || *j->p == 'E')) {
        j_error(j, "only whole numbers are supported");
        return 0;
    }
    *out = (int)(neg ? -v : v);
    return 1;
}

static int j_skip_value(JParse *j);

static int j_skip_value(JParse *j) {
    j_skip(j);
    if (j->p >= j->end) {
        return 0;
    }
    if (*j->p == '"') {
        return j_string(j, NULL, 0);
    }
    if (*j->p == '{' || *j->p == '[') {
        char open = *j->p, close = open == '{' ? '}' : ']';
        j->p++;
        j_skip(j);
        if (j->p < j->end && *j->p == close) {
            j->p++;
            return 1;
        }
        for (;;) {
            if (open == '{') {
                if (!j_string(j, NULL, 0) || !j_expect(j, ':')) return 0;
            }
            if (!j_skip_value(j)) return 0;
            j_skip(j);
            if (j->p < j->end && *j->p == ',') { j->p++; continue; }
            if (j->p < j->end && *j->p == close) { j->p++; return 1; }
            j_error(j, "expected ',' or '%c'", close);
            return 0;
        }
    }
    if (j->end - j->p >= 4 && strncmp(j->p, "true", 4) == 0) { j->p += 4; return 1; }
    if (j->end - j->p >= 5 && strncmp(j->p, "false", 5) == 0) { j->p += 5; return 1; }
    if (j->end - j->p >= 4 && strncmp(j->p, "null", 4) == 0) { j->p += 4; return 1; }
    j_error(j, "expected a value");
    return 0;
}

static int j_key(JParse *j, char *key, size_t cap) {
    if (!j_string(j, key, cap)) {
        return 0;
    }
    return j_expect(j, ':');
}

static int valid_name(const char *s, int allow_space) {
    const unsigned char *p = (const unsigned char *)s;
    if (*p == '\0') return 0;
    for (; *p != '\0'; p++) {
        if (*p < 0x20 || *p >= 0x7F) return 0;
        if (!allow_space && !((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_')) return 0;
        if (allow_space && *p == '|') return 0;
    }
    return 1;
}

static int parse_item(JParse *j, MenuJsonTree *t, int parent, int index);

static int parse_values(JParse *j, MenuJsonItem *it) {
    int n = 0;

    if (!j_expect(j, '[')) {
        return 0;
    }
    j_skip(j);
    if (j->p < j->end && *j->p == ']') {
        j_error(j, "a picker needs two values");
        return 0;
    }
    for (;;) {
        int haveText = 0, haveValue = 0;
        if (n == 2) {
            j_error(j, "a picker has exactly two values");
            return 0;
        }
        if (!j_expect(j, '{')) {
            return 0;
        }
        j_skip(j);
        if (j->p < j->end && *j->p == '}') {
            j_error(j, "a value needs text and a number");
            return 0;
        }
        for (;;) {
            char key[24];
            if (!j_key(j, key, sizeof(key))) {
                return 0;
            }
            if (strcmp(key, "text") == 0) {
                if (haveText) { j_error(j, "text is given twice"); return 0; }
                if (!j_string(j, it->values[n].text, sizeof(it->values[n].text))) return 0;
                haveText = 1;
                if (!valid_name(it->values[n].text, 1)) {
                    j_error(j, "a value's text is empty or has an unsupported character");
                    return 0;
                }
            } else if (strcmp(key, "value") == 0) {
                if (haveValue) { j_error(j, "value is given twice"); return 0; }
                if (!j_int(j, &it->values[n].value)) return 0;
                haveValue = 1;
            } else {
                j_error(j, "unknown key \"%s\" in a value", key);
                return 0;
            }
            j_skip(j);
            if (j->p < j->end && *j->p == ',') { j->p++; continue; }
            if (!j_expect(j, '}')) return 0;
            break;
        }
        if (!haveText || !haveValue) {
            j_error(j, "a value needs text and a number");
            return 0;
        }
        n++;
        j_skip(j);
        if (j->p < j->end && *j->p == ',') { j->p++; continue; }
        if (!j_expect(j, ']')) return 0;
        break;
    }
    if (n != 2) {
        j_error(j, "a picker has exactly two values");
        return 0;
    }
    if (it->values[0].value == it->values[1].value) {
        j_error(j, "a picker's two values are the same");
        return 0;
    }
    if (strcmp(it->values[0].text, it->values[1].text) == 0) {
        j_error(j, "a picker's two texts are the same");
        return 0;
    }
    it->valueCount = n;
    return 1;
}

static int parse_children(JParse *j, MenuJsonTree *t, int parent, MenuJsonItem *it) {
    if (++j->depth > MENU_JSON_MAX_DEPTH) {
        j_error(j, "the tree is nested too deeply");
        return 0;
    }
    if (!j_expect(j, '[')) {
        return 0;
    }
    j_skip(j);
    if (j->p < j->end && *j->p == ']') {
        j_error(j, "a submenu needs at least one row");
        return 0;
    }
    for (;;) {
        int child;
        if (it->childCount == MENU_JSON_MAX_CHILDREN) {
            j_error(j, "a page has at most four rows");
            return 0;
        }
        if (t->count == MENU_JSON_MAX_ITEMS) {
            j_error(j, "the menu has more than %d rows", MENU_JSON_MAX_ITEMS);
            return 0;
        }
        child = t->count++;
        it->child[it->childCount++] = child;
        if (!parse_item(j, t, parent, child)) {
            return 0;
        }
        j_skip(j);
        if (j->p < j->end && *j->p == ',') { j->p++; continue; }
        if (!j_expect(j, ']')) return 0;
        break;
    }
    j->depth--;
    return 1;
}

static int parse_item(JParse *j, MenuJsonTree *t, int parent, int index) {
    MenuJsonItem *it = &t->item[index];
    int haveTitle = 0, haveDesc = 0, haveSetting = 0, haveApply = 0, haveValues = 0, haveItems = 0;
    int i;

    it->parent = parent;
    it->label = -1;
    it->valueLabel[0] = it->valueLabel[1] = -1;
    it->childCount = 0;
    it->valueCount = 0;

    if (!j_expect(j, '{')) {
        return 0;
    }
    j_skip(j);
    if (j->p < j->end && *j->p == '}') {
        j_error(j, "a row needs a title, a description and values or items");
        return 0;
    }
    for (;;) {
        char key[24];
        if (!j_key(j, key, sizeof(key))) {
            return 0;
        }
        if (strcmp(key, "title") == 0) {
            if (haveTitle) { j_error(j, "title is given twice"); return 0; }
            if (!j_string(j, it->title, sizeof(it->title))) return 0;
            haveTitle = 1;
            if (!valid_name(it->title, 1)) {
                j_error(j, "a title is empty or has an unsupported character");
                return 0;
            }
        } else if (strcmp(key, "description") == 0) {
            if (haveDesc) { j_error(j, "description is given twice"); return 0; }
            if (!j_string(j, it->desc, sizeof(it->desc))) return 0;
            haveDesc = 1;
            if (it->desc[0] == '\0') {
                j_error(j, "a description is empty");
                return 0;
            }
        } else if (strcmp(key, "setting") == 0) {
            if (haveSetting) { j_error(j, "setting is given twice"); return 0; }
            if (!j_string(j, it->setting, sizeof(it->setting))) return 0;
            haveSetting = 1;
            if (!valid_name(it->setting, 0)) {
                j_error(j, "a setting name must be a-z, 0-9 and _");
                return 0;
            }
        } else if (strcmp(key, "apply") == 0) {
            if (haveApply) { j_error(j, "apply is given twice"); return 0; }
            if (!j_string(j, it->apply, sizeof(it->apply))) return 0;
            haveApply = 1;
            if (it->apply[0] != '\0' && strcmp(it->apply, "setting") != 0 && strcmp(it->apply, "widescreen") != 0 &&
                strcmp(it->apply, "frame_skip") != 0) {
                j_error(j, "unknown apply hook \"%s\"", it->apply);
                return 0;
            }
        } else if (strcmp(key, "values") == 0) {
            if (haveValues) { j_error(j, "values is given twice"); return 0; }
            if (!parse_values(j, it)) return 0;
            haveValues = 1;
        } else if (strcmp(key, "items") == 0) {
            if (haveItems) { j_error(j, "items is given twice"); return 0; }
            if (!parse_children(j, t, index, it)) return 0;
            haveItems = 1;
        } else {
            j_error(j, "unknown key \"%s\"", key);
            return 0;
        }
        j_skip(j);
        if (j->p < j->end && *j->p == ',') { j->p++; continue; }
        if (!j_expect(j, '}')) return 0;
        break;
    }
    if (!haveTitle || !haveDesc) {
        j_error(j, "a row needs a title and a description");
        return 0;
    }
    if (haveItems == haveValues) {
        j_error(j, haveItems ? "a row has both values and items" : "a row needs values or items");
        return 0;
    }
    if (haveValues) {
        if (!haveSetting) {
            j_error(j, "a picker needs a setting");
            return 0;
        }
        if (haveItems) {
            j_error(j, "a picker cannot have items");
            return 0;
        }
        if (strcmp(it->setting, "widescreen") == 0) {
            int hasOff = 0, hasOn = 0;
            for (i = 0; i < 2; i++) {
                if (it->values[i].value == 0) hasOff = 1;
                if (it->values[i].value == 1) hasOn = 1;
            }
            if (!hasOff || !hasOn) {
                j_error(j, "widescreen has only Off (0) and On (1)");
                return 0;
            }
        }
    } else {
        if (haveSetting || haveApply) {
            j_error(j, "a submenu cannot have a setting");
            return 0;
        }
        for (i = 0; i < it->childCount; i++) {
            int k;
            for (k = 0; k < i; k++) {
                if (strcmp(t->item[it->child[i]].title, t->item[it->child[k]].title) == 0) {
                    j_error(j, "two rows of a page are named \"%s\"", t->item[it->child[i]].title);
                    return 0;
                }
            }
        }
    }
    return 1;
}

static int parse_tree(const char *text, size_t len, MenuJsonTree *t, char *why, size_t whyLen) {
    JParse j;
    int haveVersion = 0, haveScreen = 0, version = 0;

    memset(t, 0, sizeof(*t));
    if (why != NULL && whyLen > 0) {
        why[0] = '\0';
    }
    memset(&j, 0, sizeof(j));
    j.start = j.p = text;
    j.end = text + len;
    j.why = why;
    j.whyLen = whyLen;

    j_skip(&j);
    if (!j_expect(&j, '{')) {
        return 0;
    }
    j_skip(&j);
    if (j.p < j.end && *j.p == '}') {
        j_error(&j, "\"version\" and \"screen\" are missing");
        return 0;
    }
    for (;;) {
        char key[24];
        if (!j_key(&j, key, sizeof(key))) {
            return 0;
        }
        if (strcmp(key, "version") == 0) {
            if (haveVersion) { j_error(&j, "version is given twice"); return 0; }
            if (!j_int(&j, &version)) return 0;
            haveVersion = 1;
        } else if (strcmp(key, "screen") == 0) {
            if (haveScreen) { j_error(&j, "screen is given twice"); return 0; }
            if (!j_expect(&j, '[')) return 0;
            j_skip(&j);
            if (j.p < j.end && *j.p == ']') {
                j_error(&j, "the Screen page needs at least one row");
                return 0;
            }
            for (;;) {
                int root;
                if (t->rootCount == MENU_JSON_MAX_CHILDREN) {
                    j_error(&j, "the Screen page has at most four rows");
                    return 0;
                }
                if (t->count == MENU_JSON_MAX_ITEMS) {
                    j_error(&j, "the menu has more than %d rows", MENU_JSON_MAX_ITEMS);
                    return 0;
                }
                root = t->count++;
                t->root[t->rootCount++] = root;
                if (!parse_item(&j, t, -1, root)) {
                    return 0;
                }
                j_skip(&j);
                if (j.p < j.end && *j.p == ',') { j.p++; continue; }
                if (!j_expect(&j, ']')) return 0;
                break;
            }
            haveScreen = 1;
        } else {
            j_error(&j, "unknown key \"%s\"", key);
            return 0;
        }
        j_skip(&j);
        if (j.p < j.end && *j.p == ',') { j.p++; continue; }
        if (!j_expect(&j, '}')) return 0;
        break;
    }
    if (!haveVersion || !haveScreen) {
        j_error(&j, "\"version\" and \"screen\" are both needed");
        return 0;
    }
    if (version != 1) {
        j_error(&j, "version must be 1");
        return 0;
    }
    j_skip(&j);
    if (j.p != j.end) {
        j_error(&j, "text after the menu");
        return 0;
    }
    t->loaded = 1;
    return 1;
}

/* Which path the file was last looked for: beside bt3_settings.txt, or bt3_menu.json in the current
   directory when settings have no path. Empty on the PS3 when settings are switched off (the tree is built in). */
static const char *menu_path(void) {
    const char *settings = Port_SettingsPath();
    const char *slash = NULL, *p;

    sPath[0] = '\0';
    if (settings == NULL || settings[0] == '\0') {
#if defined(PORT_PS3)
        return NULL;
#else
        snprintf(sPath, sizeof(sPath), "bt3_menu.json");
        return sPath;
#endif
    }
    for (p = settings; *p != '\0'; p++) {
        if (*p == '/' || *p == '\\') {
            slash = p;
        }
    }
    if (slash == NULL) {
        snprintf(sPath, sizeof(sPath), "bt3_menu.json");
    } else {
        size_t n = (size_t)(slash - settings) + 1;
        if (n + strlen("bt3_menu.json") >= sizeof(sPath)) {
            return NULL;
        }
        memcpy(sPath, settings, n);
        memcpy(sPath + n, "bt3_menu.json", strlen("bt3_menu.json") + 1);
    }
    return sPath;
}

static int read_file(const char *path, char *buf, size_t cap, size_t *len) {
    FILE *fp;
    long n;

    *len = 0;
    if (path == NULL || path[0] == '\0') {
        return 0;
    }
    fp = fopen(path, "rb");
    if (fp == NULL) {
        return 0;
    }
    if (fseek(fp, 0, SEEK_END) != 0 || (n = ftell(fp)) < 0 || (size_t)n >= cap || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return 0;
    }
    if (n > 0 && fread(buf, 1, (size_t)n, fp) != (size_t)n) {
        fclose(fp);
        return 0;
    }
    fclose(fp);
    buf[n] = '\0';
    *len = (size_t)n;
    return 1;
}

int MenuJson_Load(void) {
    const char *path;
    static char buf[MENU_JSON_MAX_FILE + 1];
    size_t len = 0;
    char why[200];

    if (sHaveActive) {
        return 1;
    }
    path = menu_path();
    if (read_file(path, buf, sizeof(buf), &len)) {
        if (parse_tree(buf, len, &sScratch, why, sizeof(why))) {
            memcpy(&sActive, &sScratch, sizeof(sActive));
            sHaveActive = 1;
            return 1;
        }
        fprintf(stderr, "bt3: menu json: %s: %s; using the built-in tree\n", path, why[0] != '\0' ? why : "not valid");
    } else if (path != NULL && path[0] != '\0') {
        fprintf(stderr, "bt3: menu json: %s not found; using the built-in tree\n", path);
    }
    if (!parse_tree(kDefaultMenu, strlen(kDefaultMenu), &sScratch, why, sizeof(why))) {
        fprintf(stderr, "bt3: menu json: the built-in tree is not valid: %s\n", why[0] != '\0' ? why : "unknown reason");
        return 0;
    }
    memcpy(&sActive, &sScratch, sizeof(sActive));
    sHaveActive = 1;
    return 1;
}

const MenuJsonTree *MenuJson_Get(void) {
    if (!sHaveActive && !MenuJson_Load()) {
        return NULL;
    }
    return sHaveActive ? &sActive : NULL;
}

MenuJsonTree *MenuJson_Mutable(void) {
    if (!sHaveActive && !MenuJson_Load()) {
        return NULL;
    }
    return sHaveActive ? &sActive : NULL;
}

const char *MenuJson_Path(void) {
    return sPath[0] != '\0' ? sPath : NULL;
}

void MenuJson_Forget(void) {
    sHaveActive = 0;
    sPath[0] = '\0';
    memset(&sActive, 0, sizeof(sActive));
    memset(&sScratch, 0, sizeof(sScratch));
}
