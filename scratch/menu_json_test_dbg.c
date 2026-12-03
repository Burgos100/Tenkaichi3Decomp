/* Host test for port/src/menu_json.c (not part of the game build). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "menu_json.h"

const char *Port_SettingsPath(void) {
    return getenv("BT3_SETTINGS");
}

static int failures;

static void check(int ok, const char *what) {
    if (!ok) {
        fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

static void write_file(const char *path, const char *text) {
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) {
        perror(path);
        exit(2);
    }
    fputs(text, fp);
    fclose(fp);
}

static char *read_file(const char *path) {
    FILE *fp = fopen(path, "rb");
    long size;
    char *buf;

    if (fp == NULL) {
        perror(path);
        exit(2);
    }
    fseek(fp, 0, SEEK_END);
    size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    buf = malloc((size_t)size + 1);
    if (buf == NULL || fread(buf, 1, (size_t)size, fp) != (size_t)size) {
        fprintf(stderr, "read: %s\n", path);
        exit(2);
    }
    buf[size] = 0;
    fclose(fp);
    return buf;
}

/* A stable dump of the tree, to compare a file with the built-in one. */
static void dump_item(const MenuJsonTree *t, int node, FILE *out) {
    const MenuJsonItem *it = &t->item[node];
    int i;

    fprintf(out, "{%s|%s|%s|%s", it->title, it->desc, it->setting, it->apply);
    for (i = 0; i < it->valueCount; i++) {
        fprintf(out, "|%s=%d", it->values[i].text, it->values[i].value);
    }
    for (i = 0; i < it->childCount; i++) {
        fputc('[', out);
        dump_item(t, it->child[i], out);
        fputc(']', out);
    }
    fputc('}', out);
}

static char *dump_tree(const MenuJsonTree *t) {
    char *buf = NULL;
    size_t size = 0;
    FILE *out = open_memstream(&buf, &size);
    int i;

    if (out == NULL) {
        return NULL;
    }
    for (i = 0; i < t->rootCount; i++) {
        dump_item(t, t->root[i], out);
    }
    fclose(out);
    return buf;
}


static void expect_root(const char *title) {
    const MenuJsonTree *t = MenuJson_Get();
    check(t != NULL, "a tree");
    if (t == NULL) {
        return;
    }
    check(t->rootCount == 1, "one root row");
    check(t->rootCount > 0 && strcmp(t->item[t->root[0]].title, title) == 0, "the root title");
}

static const char kCustom[] =
    "{\n"
    "  \"version\": 1,\n"
    "  \"screen\": [\n"
    "    {\n"
    "      \"title\": \"Test\",\n"
    "      \"description\": \"A test tree.\",\n"
    "      \"items\": [\n"
    "        {\n"
    "          \"title\": \"Widescreen\",\n"
    "          \"description\": \"Off or on.\",\n"
    "          \"setting\": \"widescreen\",\n"
    "          \"values\": [\n"
    "            { \"text\": \"Off\", \"value\": 0 },\n"
    "            { \"text\": \"On\", \"value\": 1 }\n"
    "          ]\n"
    "        },\n"
    "        {\n"
    "          \"title\": \"Other\",\n"
    "          \"description\": \"More.\",\n"
    "          \"items\": [\n"
    "            {\n"
    "              \"title\": \"Skip Logos\",\n"
    "              \"description\": \"Skip them.\",\n"
    "              \"setting\": \"skip_logos\",\n"
    "              \"values\": [\n"
    "                { \"text\": \"Off\", \"value\": 0 },\n"
    "                { \"text\": \"On\", \"value\": 1 }\n"
    "              ]\n"
    "            }\n"
    "          ]\n"
    "        }\n"
    "      ]\n"
    "    }\n"
    "  ]\n"
    "}\n";

int main(void) {
    const MenuJsonTree *t;
    const char *settings = "/tmp/bt3menujson/bt3_settings.txt";

    mkdir("/tmp/bt3menujson", 0700);
    setenv("BT3_SETTINGS", settings, 1);

    write_file("/tmp/bt3menujson/bt3_menu.json", kCustom);
    MenuJson_Forget();
    check(MenuJson_Load(), "the custom tree loads");
    expect_root("Test");
    t = MenuJson_Get();
    if (t != NULL && t->rootCount == 1) {
        const MenuJsonItem *g = &t->item[t->root[0]];
        check(g->childCount == 2, "two rows under Test");
        check(g->childCount == 2 && strcmp(t->item[g->child[0]].title, "Widescreen") == 0, "the first row");
        check(g->childCount == 2 && t->item[g->child[0]].valueCount == 2, "two values");
        check(g->childCount == 2 && strcmp(t->item[g->child[1]].title, "Other") == 0, "the submenu");
        check(g->childCount == 2 && t->item[g->child[1]].childCount == 1, "one row under Other");
    }

    /* A missing file uses the built-in tree. */
    remove("/tmp/bt3menujson/bt3_menu.json");
    MenuJson_Forget();
    check(MenuJson_Load(), "the built-in tree loads");
    expect_root("Graphics");
    t = MenuJson_Get();
    check(t != NULL && t->rootCount == 1 && t->item[t->root[0]].childCount == 3, "Graphics has three rows");
    check(t != NULL && t->rootCount == 1 && t->item[t->item[t->root[0]].child[2]].childCount == 3, "Other has three rows");

    /* The shipped bt3_menu.json is the same tree as the built-in one. */
    {
        char *builtin = dump_tree(MenuJson_Get());
        char *shipped = read_file("port/ps3/bt3_menu.json");
        char *fromFile;

        write_file("/tmp/bt3menujson/bt3_menu.json", shipped);
        MenuJson_Forget();
        check(MenuJson_Load(), "the shipped file loads");
        fromFile = dump_tree(MenuJson_Get());
        if (builtin == NULL || fromFile == NULL || strcmp(builtin, fromFile) != 0) {
            fprintf(stderr, "BUILTIN: %s\nFROMFILE: %s\n", builtin ? builtin : "(null)",
                    fromFile ? fromFile : "(null)");
        }
        check(builtin != NULL && fromFile != NULL && strcmp(builtin, fromFile) == 0,
              "the shipped file matches the built-in tree");
        free(fromFile);
        free(shipped);
        free(builtin);
    }

    /* Widescreen 2 is rejected; the built-in tree comes back. */
    write_file("/tmp/bt3menujson/bt3_menu.json",
               "{\"version\":1,\"screen\":[{\"title\":\"Test\",\"description\":\"x\",\"items\":["
               "{\"title\":\"Widescreen\",\"description\":\"x\",\"setting\":\"widescreen\",\"values\":["
               "{\"text\":\"Off\",\"value\":0},{\"text\":\"On\",\"value\":2}]}]}]}");
    MenuJson_Forget();
    check(MenuJson_Load(), "a bad file falls back");
    expect_root("Graphics");

    /* Five rows are rejected. */
    write_file("/tmp/bt3menujson/bt3_menu.json",
               "{\"version\":1,\"screen\":[{\"title\":\"Test\",\"description\":\"x\",\"items\":["
               "{\"title\":\"A\",\"description\":\"x\",\"setting\":\"a\",\"values\":[{\"text\":\"0\",\"value\":0},{\"text\":\"1\",\"value\":1}]},"
               "{\"title\":\"B\",\"description\":\"x\",\"setting\":\"b\",\"values\":[{\"text\":\"0\",\"value\":0},{\"text\":\"1\",\"value\":1}]},"
               "{\"title\":\"C\",\"description\":\"x\",\"setting\":\"c\",\"values\":[{\"text\":\"0\",\"value\":0},{\"text\":\"1\",\"value\":1}]},"
               "{\"title\":\"D\",\"description\":\"x\",\"setting\":\"d\",\"values\":[{\"text\":\"0\",\"value\":0},{\"text\":\"1\",\"value\":1}]},"
               "{\"title\":\"E\",\"description\":\"x\",\"setting\":\"e\",\"values\":[{\"text\":\"0\",\"value\":0},{\"text\":\"1\",\"value\":1}]}]}]}");
    MenuJson_Forget();
    check(MenuJson_Load(), "too many rows falls back");
    expect_root("Graphics");

    if (failures == 0) {
        printf("menu_json: all tests passed\n");
    }
    return failures == 0 ? 0 : 1;
}
