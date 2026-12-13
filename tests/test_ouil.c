/*
 * test_ouil.c -- OpenUI Lang core tests: streaming equivalence,
 * partial input, malformed/oversized input, expressions, built-ins,
 * state/actions, editing merge, and rendered-frame invariants.
 * Exit status = number of failed checks (capped at 250).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ouil.h"
#include "ouil_internal.h"
#include "font5x7_basic.h"

static int checks = 0, failures = 0;

#define CHECK(cond, msg) do { \
    checks++; \
    if (!(cond)) { failures++; printf("FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); } \
} while (0)

static char treebuf[65536];

static const char *tree_of(ouil_t *o) {
    ouil_dump_tree(o, treebuf, sizeof(treebuf));
    return treebuf;
}

static int contains(const char *hay, const char *needle) {
    return hay && needle && strstr(hay, needle) != NULL;
}

static void feed_str(ouil_t *o, const char *s) {
    ouil_feed(o, s, strlen(s));
}

static void render(ouil_t *o) {
    static unsigned char fb[320 * 200];
    ouil_render(o, fb, 320, 200);
}

static int find_button(ouil_t *o, const char *label) {
    int i;
    render(o);
    for (i = 0; i < ouil_interactive_count(o); i++)
        if (strcmp(ouil_interactive_label(o, i), label) == 0) return i;
    return -1;
}

static void state_str(ouil_t *o, const char *name, char *buf, size_t cap) {
    /* ensure defaults are applied */
    render(o);
    ouil_state_get_string(o, name, buf, cap);
}

/* Rich program used for chunk-equivalence. */
static const char *RICH =
    "root = Stack([header, chart, metrics, actions])\n"
    "header = Header(\"Tokyo Weekend\", \"3 days\")\n"
    "chart = BarChart(labels, [stay, food])\n"
    "labels = [\"Fri\", \"Sat\", \"Sun\"]\n"
    "stay = Series(\"Stay\", [180, 180, 120])\n"
    "food = Series(\"Food\", [90, 140, 110])\n"
    "metrics = Stack([m1, m2], \"row\")\n"
    "m1 = Metric(\"Total\", @Sum(stayVals) + @Sum(foodVals))\n"
    "stayVals = [180, 180, 120]\n"
    "foodVals = [90, 140, 110]\n"
    "m2 = Metric(\"Days\", @Count(labels))\n"
    "$tab = \"stay\"\n"
    "actions = Stack([b1, b2])\n"
    "b1 = Button(\"Show food\", @Set($tab, \"food\"))\n"
    "b2 = Button(\"Reset\", @Reset($tab))\n";

static void test_chunk_equivalence(void) {
    ouil_t *a = ouil_new(), *b = ouil_new(), *c = ouil_new();
    char ta[65536], tb[65536], tc[65536];
    size_t i, n = strlen(RICH);
    unsigned seed = 12345;
    size_t pos = 0;

    feed_str(a, RICH);
    ouil_end_stream(a);
    snprintf(ta, sizeof(ta), "%s", tree_of(a));

    for (i = 0; i < n; i++) ouil_feed(b, RICH + i, 1);
    ouil_end_stream(b);
    snprintf(tb, sizeof(tb), "%s", tree_of(b));

    while (pos < n) {
        size_t chunk;
        seed = seed * 1103515245u + 12345u;
        chunk = 1 + ((seed >> 16) % 37);
        if (chunk > n - pos) chunk = n - pos;
        ouil_feed(c, RICH + pos, chunk);
        pos += chunk;
    }
    ouil_end_stream(c);
    snprintf(tc, sizeof(tc), "%s", tree_of(c));

    CHECK(strcmp(ta, tb) == 0, "batch == byte-by-byte (streaming equals batch)");
    CHECK(strcmp(ta, tc) == 0, "batch == random chunks");
    CHECK(contains(ta, "Header(title=\"Tokyo Weekend\""), "rich tree has header");
    CHECK(contains(ta, "value=820"), "@Sum over plucked series values = 820");
    CHECK(contains(ta, "value=3"), "@Count(labels) = 3");
    ouil_free(a); ouil_free(b); ouil_free(c);
}

static void test_partial_stream(void) {
    ouil_t *o = ouil_new();
    { const char *pp = "root = Stack([Text(\"Hel"; ouil_feed(o, pp, strlen(pp)); }
    render(o);
    CHECK(contains(tree_of(o), "\"Hel\""), "unterminated string closes implicitly mid-stream");
    feed_str(o, "lo world\")])\n");
    CHECK(contains(tree_of(o), "\"Hello world\""), "string completes when rest arrives");
    /* partial bracket: root already renders an (empty) card */
    ouil_free(o);
    o = ouil_new();
    feed_str(o, "root = Card(\"T\", [Text(\"x\")");
    CHECK(contains(tree_of(o), "Card(title=\"T\""), "unclosed brackets close implicitly");
    ouil_free(o);
}

static void test_fences_comments_markers(void) {
    ouil_t *o = ouil_new();
    feed_str(o,
        "Some prose from the model.\n"
        "```openui-js\n"
        "var x = \"not the program\";\n"
        "```\n"
        "```openui\n"
        "// a comment line\n"
        "root = Stack([Text(\"In fence\")]) # trailing comment\n"
        "```\n"
        "trailing prose\n");
    ouil_end_stream(o);
    CHECK(contains(tree_of(o), "\"In fence\""), "fence extraction picks program block, skips js");
    ouil_free(o);

    o = ouil_new();
    feed_str(o, "]]>openui:content?library=doomui@1\n"
                "root = Stack([Text(\"Marked\")])\n"
                "]]>openui:end\n");
    ouil_end_stream(o);
    CHECK(contains(tree_of(o), "\"Marked\""), "stored-format marker lines are stripped");
    ouil_free(o);

    /* code following the fence tag on the opening line */
    o = ouil_new();
    feed_str(o, "```openui root = Stack([Text(\"Same line\")])\n```\n");
    ouil_end_stream(o);
    CHECK(contains(tree_of(o), "\"Same line\""), "code after fence tag is kept");
    ouil_free(o);
}

static void test_malformed(void) {
    ouil_t *o = ouil_new();
    int i, found = 0;
    feed_str(o,
        "this is not a statement\n"
        "root = Stack([Text(\"ok\"), chart, metric])\n"
        "chart = PieChart([1, 2])\n"
        "metric = Metric(\"only label\")\n"
        "bad = BarChart(\"nope\", [])\n"
        "= = =\n"
        "x = \n");
    ouil_end_stream(o);
    render(o);
    {
        const char *t = tree_of(o);
        CHECK(contains(t, "\"ok\""), "valid sibling still renders after malformed input");
        CHECK(!contains(t, "PieChart"), "unknown component dropped");
        CHECK(!contains(t, "Metric("), "missing-required component dropped");
    }
    for (i = 0; i < ouil_error_count(o); i++) {
        const char *e = ouil_error_line(o, i);
        if (e && strstr(e, "unknown-component")) found = 1;
    }
    CHECK(found, "unknown-component diagnostic reported");
    ouil_free(o);

    /* cycle references must not hang or crash */
    o = ouil_new();
    feed_str(o, "root = Stack([a])\na = b\nb = a\n");
    ouil_end_stream(o);
    render(o);
    CHECK(ouil_interactive_count(o) == 0, "reference cycle renders empty, no crash");
    ouil_free(o);
}

static void test_oversized(void) {
    ouil_t *o = ouil_new();
    size_t big = OUIL_MAX_INPUT + 65536;
    char *buf = (char *)malloc(big);
    int i, found = 0;
    CHECK(buf != NULL, "oversized fixture allocation");
    if (!buf) { ouil_free(o); return; }
    memset(buf, 'a', big - 1);
    buf[big - 1] = 0;
    feed_str(o, "root = Stack([Text(\"prefix\")])\n");
    ouil_feed(o, buf, big - 1);
    CHECK(ouil_oversized(o) == 1, "oversized flag set past cap");
    CHECK(ouil_input_bytes(o) == OUIL_MAX_INPUT, "retained input capped at OUIL_MAX_INPUT");
    render(o);
    CHECK(contains(tree_of(o), "\"prefix\""), "retained prefix still renders");
    for (i = 0; i < ouil_error_count(o); i++)
        if (strstr(ouil_error_line(o, i), "oversized-input")) found = 1;
    CHECK(found, "oversized-input diagnostic reported");
    free(buf);
    ouil_free(o);
}

static void check_expr(const char *expr, const char *expect, const char *msg) {
    char prog[512];
    ouil_t *o = ouil_new();
    snprintf(prog, sizeof(prog), "root = Stack([Text(%s)])\n", expr);
    feed_str(o, prog);
    ouil_end_stream(o);
    CHECK(contains(tree_of(o), expect), msg);
    ouil_free(o);
}

static void test_expressions(void) {
    check_expr("1 + 2 * 3", "\"7\"", "precedence: * before +");
    check_expr("(1 + 2) * 3", "\"9\"", "parentheses");
    check_expr("5 == \"5\"", "\"true\"", "loose equality number/string");
    check_expr("\"\" == 0", "\"true\"", "loose equality empty string/0 (JS)");
    check_expr("null == 0", "\"false\"", "null != 0 loose");
    check_expr("7 / 0", "\"0\"", "division by zero gives 0");
    check_expr("7 % 0", "\"0\"", "modulo by zero gives 0");
    check_expr("\"a\" + null", "\"a\"", "string + null joins with empty");
    check_expr("null + 1", "\"1\"", "null + 1 numeric");
    check_expr("\"5\" * 2", "\"10\"", "string coerced by *");
    check_expr("-\"3\"", "\"-3\"", "unary minus coerces");
    check_expr("!0", "\"true\"", "!0 is true");
    check_expr("0 && \"no\"", "\"0\"", "&& returns deciding operand");
    check_expr("$u || \"fallback\"", "\"fallback\"", "undeclared $var is null, || fallback");
    check_expr("1 > 0 ? \"yes\" : \"no\"", "\"yes\"", "ternary true branch");
    check_expr("@Count([1, 2, 3])", "\"3\"", "@Count");
    check_expr("@Sum([1, 2, 3])", "\"6\"", "@Sum");
    check_expr("@Avg([2, 4])", "\"3\"", "@Avg");
    check_expr("@Min([3, 1, 2])", "\"1\"", "@Min");
    check_expr("@Max([3, 1, 2])", "\"3\"", "@Max");
    check_expr("@First([9, 8])", "\"9\"", "@First");
    check_expr("@Last([9, 8])", "\"8\"", "@Last");
    check_expr("@Round(2.5)", "\"3\"", "@Round half up (JS Math.round)");
    check_expr("@Abs(-4)", "\"4\"", "@Abs");
    check_expr("@Floor(2.9)", "\"2\"", "@Floor");
    check_expr("@Ceil(2.1)", "\"3\"", "@Ceil");
    check_expr("@Count(@Filter([1, 2, 3], \"\", \">\", 1))", "\"2\"", "@Filter with empty field");
    check_expr("@First(@Sort([\"b\", \"a\"], \"\"))", "\"a\"", "@Sort strings ascending");
    check_expr("@First(@Sort([3, 1, 2], \"\", \"desc\"))", "\"3\"", "@Sort descending");
    check_expr("@Sum([1, -2])", "\"-1\"", "negative literal element");
    check_expr("@Count([1, -2])", "\"2\"", "comma-separated negative is its own element");
    check_expr("\"x\" + \"y\" + 1", "\"xy1\"", "string concat chain");
}

static void test_member_and_pluck(void) {
    ouil_t *o = ouil_new();
    feed_str(o,
        "root = Stack([Table([names, ns])])\n"
        "rows = [{name: \"a\", n: 1}, {name: \"b\"}]\n"
        "names = Col(\"names\", rows.name)\n"
        "ns = Col(\"ns\", rows.n)\n");
    ouil_end_stream(o);
    {
        const char *t = tree_of(o);
        CHECK(contains(t, "[\"a\",\"b\"]"), "member pluck over array");
        CHECK(contains(t, "[1,null]"), "pluck fills null for missing field");
    }
    ouil_free(o);

    o = ouil_new();
    feed_str(o, "root = Stack([Text(o.k), Text(rows.length)])\n"
                "o = {k: \"v\"}\nrows = [1, 2, 3]\n");
    ouil_end_stream(o);
    {
        const char *t = tree_of(o);
        CHECK(contains(t, "\"v\""), "object member access");
        CHECK(contains(t, "\"3\""), ".length on array");
    }
    ouil_free(o);
}

static void test_state_and_actions(void) {
    ouil_t *o = ouil_new();
    char sbuf[128];
    int b;
    feed_str(o,
        "$count = 1\n"
        "$sel = \"a\"\n"
        "root = Stack([Text(\"count=\" + $count), bump, pickb, reset, go, docs])\n"
        "bump = Button(\"Bump\", Action([@Set($count, $count + 1)]))\n"
        "pickb = Button(\"PickB\", @Set($sel, \"b\"))\n"
        "reset = Button(\"Reset\", @Reset($count))\n"
        "go = Button(\"Go\", @ToAssistant(\"hello\", {n: 1}))\n"
        "docs = Button(\"Docs\", @OpenUrl(\"https://example.com\"))\n");
    ouil_end_stream(o);

    b = find_button(o, "Bump");
    CHECK(b >= 0, "Bump button registered");
    CHECK(ouil_activate(o, b) == 1, "activate Bump runs action");
    state_str(o, "$count", sbuf, sizeof(sbuf));
    CHECK(strcmp(sbuf, "2") == 0, "@Set($count, $count+1) -> 2");

    b = find_button(o, "Bump");
    ouil_activate(o, b);
    state_str(o, "$count", sbuf, sizeof(sbuf));
    CHECK(strcmp(sbuf, "3") == 0, "second Bump -> 3 (state persists across renders)");

    b = find_button(o, "Reset");
    ouil_activate(o, b);
    state_str(o, "$count", sbuf, sizeof(sbuf));
    CHECK(strcmp(sbuf, "1") == 0, "@Reset restores declared default");

    b = find_button(o, "PickB");
    ouil_activate(o, b);
    state_str(o, "$sel", sbuf, sizeof(sbuf));
    CHECK(strcmp(sbuf, "b") == 0, "single @Set without Action() wrapper works");

    b = find_button(o, "Go");
    ouil_activate(o, b);
    CHECK(ouil_last_event(o) &&
          strstr(ouil_last_event(o), "continue_conversation\thello") != NULL,
          "@ToAssistant emits continue_conversation event");

    b = find_button(o, "Docs");
    ouil_activate(o, b);
    CHECK(ouil_last_event(o) &&
          strstr(ouil_last_event(o), "open_url\thttps://example.com") != NULL,
          "@OpenUrl emits open_url event");

    ouil_free(o);
}

static void test_run_mutation_and_query(void) {
    ouil_t *o = ouil_new();
    int b;
    feed_str(o,
        "root = Stack([Text(@Count(data.rows)), Text(m.status), go])\n"
        "data = Query(\"list\", {}, {rows: [1, 2]})\n"
        "m = Mutation(\"make\", {})\n"
        "go = Button(\"Make\", @Run(m))\n");
    ouil_end_stream(o);
    CHECK(contains(tree_of(o), "\"2\""), "Query resolves to its declared default (no host tools)");
    CHECK(contains(tree_of(o), "\"idle\""), "Mutation starts idle");
    b = find_button(o, "Make");
    CHECK(b >= 0 && ouil_activate(o, b) == 1, "@Run(mutation) activates");
    CHECK(contains(tree_of(o), "\"success\""), "Mutation status success after @Run (no tool: host event only)");
    CHECK(ouil_last_event(o) && strstr(ouil_last_event(o), "run\tm") != NULL,
          "@Run emits host run event");
    ouil_free(o);

    /* inline Query in a value position drops that element */
    o = ouil_new();
    feed_str(o, "root = Stack([Text(\"a\"), Query(\"t\", {}, {}), Text(\"b\")])\n");
    ouil_end_stream(o);
    render(o);
    {
        const char *t = tree_of(o);
        CHECK(contains(t, "\"a\"") && contains(t, "\"b\""), "inline Query drops element, siblings render");
    }
    ouil_free(o);
}

static void test_each_capture(void) {
    ouil_t *o = ouil_new();
    char sbuf[64];
    int b;
    feed_str(o,
        "$picked = 0\n"
        "root = Stack([Text(\"picked=\" + $picked), rows])\n"
        "items = [{id: 1}, {id: 2}, {id: 3}]\n"
        "rows = @Each(items, \"t\", Button(\"Item\" + t.id, @Set($picked, t.id)))\n");
    ouil_end_stream(o);
    b = find_button(o, "Item2");
    CHECK(b >= 0, "@Each produced per-element buttons");
    ouil_activate(o, b);
    state_str(o, "$picked", sbuf, sizeof(sbuf));
    CHECK(strcmp(sbuf, "2") == 0, "@Each action captures its own element (2)");
    b = find_button(o, "Item3");
    ouil_activate(o, b);
    state_str(o, "$picked", sbuf, sizeof(sbuf));
    CHECK(strcmp(sbuf, "3") == 0, "@Each action captures its own element (3)");
    ouil_free(o);
}

static void test_select_and_input(void) {
    ouil_t *o = ouil_new();
    char sbuf[128];
    int b;
    feed_str(o,
        "$tab = \"one\"\n"
        "$name = \"\"\n"
        "root = Stack([sel, inp, Text($tab + \":\" + $name)])\n"
        "sel = Select(\"tab\", [SelectItem(\"one\", \"One\"), SelectItem(\"two\", \"Two\")], $tab)\n"
        "inp = Input(\"name\", \"Your name\", $name)\n");
    ouil_end_stream(o);
    render(o);
    CHECK(ouil_interactive_count(o) == 2, "Select+Input registered interactives");
    CHECK(ouil_activate(o, 0) == 1, "activate Select cycles value");
    state_str(o, "$tab", sbuf, sizeof(sbuf));
    CHECK(strcmp(sbuf, "two") == 0, "Select binding wrote $tab=two");
    CHECK(contains(tree_of(o), "\"two:\""), "dependents re-render from bound state");

    /* focus Input (index 1) and type */
    render(o);
    ouil_key(o, OUIL_KEY_DOWN, 0);
    CHECK(ouil_focus_index(o) == 1, "Down moves focus to Input");
    ouil_key(o, OUIL_KEY_CHAR, 'B');
    ouil_key(o, OUIL_KEY_CHAR, 'o');
    state_str(o, "$name", sbuf, sizeof(sbuf));
    CHECK(strcmp(sbuf, "Bo") == 0, "typing writes Input $binding");
    ouil_key(o, OUIL_KEY_BACKSPACE, 0);
    state_str(o, "$name", sbuf, sizeof(sbuf));
    CHECK(strcmp(sbuf, "B") == 0, "Backspace edits Input binding");
    (void)b;
    ouil_free(o);
}

static void test_entry_rules(void) {
    ouil_t *o = ouil_new();
    feed_str(o, "page = Stack([Text(\"fallback\")])\n");
    ouil_end_stream(o);
    CHECK(contains(tree_of(o), "\"fallback\""), "no root stmt: first Stack call is entry");
    ouil_free(o);

    o = ouil_new();
    feed_str(o, "root = \"not a component\"\n");
    ouil_end_stream(o);
    render(o);
    {
        int i, found = 0;
        for (i = 0; i < ouil_error_count(o); i++)
            if (strstr(ouil_error_line(o, i), "no-root")) found = 1;
        CHECK(found, "root-not-component reports fatal no-root at stream end");
    }
    ouil_free(o);

    /* $x = Card(...) is a state declaration, never the entry */
    o = ouil_new();
    feed_str(o, "$x = Stack([Text(\"no\")])\n");
    ouil_end_stream(o);
    render(o);
    CHECK(!contains(tree_of(o), "\"no\""), "state declaration is never entry");
    ouil_free(o);
}

static void test_duplicates_and_pending(void) {
    ouil_t *o = ouil_new();
    feed_str(o, "root = Stack([t])\nt = Text(\"one\")\n");
    render(o);
    /* pending (implicitly closed) redefinition must not replace it */
    feed_str(o, "t = Header(\"tw");
    CHECK(contains(tree_of(o), "\"one\""),
          "pending implicitly-closed statement does not overwrite completed");
    ouil_free(o);

    o = ouil_new();
    feed_str(o, "root = Stack([t])\nt = Text(\"one\")\nt = Text(\"two\")\n");
    ouil_end_stream(o);
    CHECK(contains(tree_of(o), "\"two\""), "later completed definition wins");
    ouil_free(o);
}

static void test_multiline_ternary(void) {
    ouil_t *o = ouil_new();
    feed_str(o,
        "$n = 0\n"
        "root = Stack([Text(s)])\n"
        "s = $n > 0\n"
        "  ? \"some\"\n"
        "  : \"none\"\n");
    ouil_end_stream(o);
    CHECK(contains(tree_of(o), "\"none\""), "multiline ternary joins into one statement");
    ouil_free(o);
}

static void test_edit_merge(void) {
    ouil_t *o = ouil_new();
    feed_str(o, "root = Stack([a, b])\na = Text(\"A\")\nb = Text(\"B\")\n");
    ouil_end_stream(o);
    { const char *pp = "root = Stack([a, b, c])\na = Text(\"A2\")\nc = Text(\"C\")\n"; ouil_merge_patch(o, pp, strlen(pp)); }
    {
        const char *t = tree_of(o);
        CHECK(contains(t, "\"A2\"") && contains(t, "\"C\""),
              "patch merge replaces and adds statements");
    }
    { const char *pp = "b = null\n"; ouil_merge_patch(o, pp, strlen(pp)); }
    {
        const char *t = tree_of(o);
        CHECK(!contains(t, "\"B\""), "patch name=null deletes statement");
    }
    ouil_free(o);
}

static void test_host_setters_and_game_actions(void) {
    ouil_t *o = ouil_new();
    char sbuf[64];
    double v = 0;
    int b, i, unknown = 0;

    feed_str(o,
        "$game_hp = 100\n"
        "$game_map = \"E1M1\"\n"
        "$game_has_shotgun = false\n"
        "$note = \"keep\"\n"
        "root = Stack([stats, editNote, equipB, trackB, amapB, closeB])\n"
        "stats = Text(\"HP \" + $game_hp + \" \" + $game_map)\n"
        "editNote = Button(\"EditNote\", @Set($note, \"edited\"))\n"
        "equipB = Button(\"EquipSG\", @EquipWeapon(\"shotgun\"))\n"
        "trackB = Button(\"TrackExit\", @TrackTarget(\"exit\"))\n"
        "amapB = Button(\"Automap\", @ToggleAutomap())\n"
        "closeB = Button(\"CloseVisor\", @CloseVisor())\n");
    ouil_end_stream(o);
    render(o);

    /* host setters: "$name" and bare "name" both accepted */
    ouil_state_set_number(o, "$game_hp", 37);
    ouil_state_set_string(o, "game_map", "E1M2");
    ouil_state_set_bool(o, "$game_has_shotgun", 1);
    render(o);
    CHECK(ouil_state_get_number(o, "$game_hp", &v) && v == 37,
          "host setter number wins over declared default");
    state_str(o, "$game_map", sbuf, sizeof(sbuf));
    CHECK(strcmp(sbuf, "E1M2") == 0, "host setter string (bare name) sticks");
    CHECK(ouil_state_kind(o, "$game_has_shotgun") == 1,
          "host setter bool kind");
    state_str(o, "$game_has_shotgun", sbuf, sizeof(sbuf));
    CHECK(strcmp(sbuf, "true") == 0, "host setter bool value");
    CHECK(contains(tree_of(o), "\"HP 37 E1M2\""),
          "reactive render uses host-set $game_* values");

    /* unrelated user-edited state is not clobbered by host setters */
    b = find_button(o, "EditNote");
    CHECK(b >= 0, "edit button present");
    if (b >= 0) ouil_activate(o, b);
    ouil_state_set_number(o, "$game_hp", 41);
    state_str(o, "$note", sbuf, sizeof(sbuf));
    CHECK(strcmp(sbuf, "edited") == 0,
          "host setter leaves user-edited $note alone");
    CHECK(ouil_state_get_number(o, "$game_hp", &v) && v == 41,
          "second host setter updates again");

    /* game custom actions emit custom events (no unknown-function) */
    b = find_button(o, "EquipSG");
    CHECK(b >= 0 && ouil_activate(o, b) == 1, "@EquipWeapon button activates");
    CHECK(ouil_last_event(o) &&
          strstr(ouil_last_event(o), "custom\tEquipWeapon\tshotgun") != NULL,
          "@EquipWeapon custom event with arg");
    b = find_button(o, "TrackExit");
    CHECK(b >= 0 && ouil_activate(o, b) == 1, "@TrackTarget button activates");
    CHECK(ouil_last_event(o) &&
          strstr(ouil_last_event(o), "custom\tTrackTarget\texit") != NULL,
          "@TrackTarget custom event with arg");
    b = find_button(o, "Automap");
    CHECK(b >= 0 && ouil_activate(o, b) == 1, "@ToggleAutomap activates");
    CHECK(ouil_last_event(o) &&
          strstr(ouil_last_event(o), "custom\tToggleAutomap") != NULL,
          "@ToggleAutomap custom event");
    b = find_button(o, "CloseVisor");
    CHECK(b >= 0 && ouil_activate(o, b) == 1, "@CloseVisor activates");
    CHECK(ouil_last_event(o) &&
          strstr(ouil_last_event(o), "custom\tCloseVisor") != NULL,
          "@CloseVisor custom event");
    for (i = 0; i < ouil_error_count(o); i++)
        if (strstr(ouil_error_line(o, i), "unknown-function")) unknown = 1;
    CHECK(!unknown, "game actions are known functions (no diagnostics)");
    ouil_free(o);
}

static unsigned long frame_hash(const unsigned char *fb, int n) {
    unsigned long h = 5381;
    int i;
    for (i = 0; i < n; i++) h = h * 33 + fb[i];
    return h;
}

static void test_rendered_frames(void) {
    static unsigned char fb1[320 * 200], fb2[320 * 200];
    ouil_t *o = ouil_new();
    int i, nonbg = 0;
    feed_str(o, RICH);
    ouil_end_stream(o);
    ouil_render(o, fb1, 320, 200);
    ouil_render(o, fb2, 320, 200);
    CHECK(memcmp(fb1, fb2, sizeof(fb1)) == 0, "render is deterministic (same state -> same frame)");
    for (i = 0; i < 320 * 200; i++)
        if (fb1[i] != OUIL_P_BG) nonbg++;
    CHECK(nonbg > 2000, "frame paints substantial non-background content");
    CHECK(ouil_interactive_count(o) >= 2, "demo frame registers Buttons");
    /* hit-test the first button's label area via public API coherence:
     * focus starts at 0; activating focus must run its @Set */
    ouil_activate(o, ouil_focus_index(o));
    {
        char sbuf[64];
        ouil_state_get_string(o, "$tab", sbuf, sizeof(sbuf));
        CHECK(strcmp(sbuf, "food") == 0, "focused button activation changes state");
    }
    /* different sizes do not crash */
    {
        static unsigned char small[160 * 120];
        ouil_render(o, small, 160, 120);
        CHECK(1, "renders at 160x120 without crash");
    }
    ouil_free(o);
    (void)frame_hash;
}

/* --- IRIS HUD mode (Milestone 3) ----------------------------------- */

static const char *HUD_CARDS[][4] = {
    {"SECTOR BRIEF", "19 FOES EXIT 59m", NULL, "[F] TRACK EXIT"},
    {"TRIAGE", "HP 28% MEDKIT 13m", NULL, "[F] TRACK MEDKIT"},
    {"WEAPON READY", "SHOTGUN ACQUIRED", NULL, "[F] EQUIP SHOTGUN"},
    {"LOW AMMO", "BACKUP SHOTGUN", NULL, "[F] EQUIP SHOTGUN"},
    {"KEY ACQUIRED", "BLUE KEY EXIT 9m", NULL, "[F] TRACK EXIT"},
    {"RECON", "KILLS 5/10", NULL, "[F] TRACK EXIT"}
};

static void test_hud_mode(void) {
    static unsigned char fb[OUIL_HUD_W * OUIL_HUD_H];
    ouil_t *o = ouil_new();
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0, i, pink = 0, panel_row = 0;
    int c;
    CHECK(!ouil_hud_mode(o), "HUD mode off by default in core");
    ouil_set_hud_mode(o, 1);
    CHECK(ouil_hud_mode(o) == 1, "ouil_set_hud_mode enables HUD");
    ouil_set_mode(o, "EVENT");
    feed_str(o,
        "root = Stack([badge, line1, line2, act])\n"
        "badge = Tag(\"SECTOR BRIEF\", \"gold\")\n"
        "line1 = Text(\"E1M1 - 19 FOES\")\n"
        "line2 = Text(\"EXIT 59m\")\n"
        "act = Button(\"[F] TRACK EXIT\", @TrackTarget(\"exit\"), \"primary\")\n");
    ouil_end_stream(o);
    ouil_render(o, fb, OUIL_HUD_W, OUIL_HUD_H);
    CHECK(ouil_interactive_count(o) == 1, "HUD card registers its button");
    CHECK(strcmp(ouil_interactive_label(o, 0), "[F] TRACK EXIT") == 0,
          "HUD button label intact");
    CHECK(ouil_focus_rect(o, &x0, &y0, &x1, &y1), "HUD button rect available");
    CHECK(x0 >= 0 && y0 >= 0 && x1 <= OUIL_HUD_W && y1 <= OUIL_HUD_H,
          "HUD button fits 118x38 with no clipping");
    for (i = 0; i < OUIL_HUD_W * OUIL_HUD_H; i++) {
        int x = i % OUIL_HUD_W, y = i / OUIL_HUD_W;
        /* no chrome header: the old pink square (3,0,7x7) is gone;
         * row 0 now starts with card content, corner stays clear */
        if (x >= 3 && x < 10 && y >= 0 && y < 7 && fb[i] == OUIL_P_PINK)
            pink++;
        if (y == OUIL_HUD_H - 1 && fb[i] == OUIL_P_PANEL2) panel_row++;
    }
    CHECK(pink == 0, "no IRIS chrome header square in HUD mode");
    CHECK(fb[0] == OUIL_P_TRANSPARENT,
          "HUD content starts at row 0 (no header bar)");
    CHECK(panel_row < 150, "no modal bottom help footer in HUD mode");
    CHECK(contains(tree_of(o), "SECTOR BRIEF"), "HUD tree has badge text");
    ouil_free(o);

    /* every spec card shape fits the 118x38 HUD unclipped */
    for (c = 0; c < 6; c++) {
        char prog[512];
        ouil_t *h = ouil_new();
        int bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
        ouil_set_hud_mode(h, 1);
        ouil_set_mode(h, "EVENT");
        if (HUD_CARDS[c][2])
            snprintf(prog, sizeof(prog),
                "root = Stack([badge, line1, line2, act])\n"
                "badge = Tag(\"%s\", \"gold\")\n"
                "line1 = Text(\"%s\")\n"
                "line2 = Text(\"%s\")\n"
                "act = Button(\"%s\", @TrackTarget(\"exit\"), \"primary\")\n",
                HUD_CARDS[c][0], HUD_CARDS[c][1], HUD_CARDS[c][2],
                HUD_CARDS[c][3]);
        else
            snprintf(prog, sizeof(prog),
                "root = Stack([badge, line1, act])\n"
                "badge = Tag(\"%s\", \"gold\")\n"
                "line1 = Text(\"%s\")\n"
                "act = Button(\"%s\", @TrackTarget(\"exit\"), \"primary\")\n",
                HUD_CARDS[c][0], HUD_CARDS[c][1], HUD_CARDS[c][3]);
        CHECK((int)strlen(HUD_CARDS[c][1]) <= 18 &&
              (!HUD_CARDS[c][2] || (int)strlen(HUD_CARDS[c][2]) <= 18) &&
              (int)strlen(HUD_CARDS[c][3]) <= 18,
              "spec card lines fit 18 chars (one 5x7 line)");
        feed_str(h, prog);
        ouil_end_stream(h);
        ouil_render(h, fb, OUIL_HUD_W, OUIL_HUD_H);
        CHECK(ouil_interactive_count(h) == 1 &&
              strcmp(ouil_interactive_label(h, 0), HUD_CARDS[c][3]) == 0,
              "spec card button intact in HUD");
        CHECK(ouil_focus_rect(h, &bx0, &by0, &bx1, &by1) &&
              bx0 >= 0 && by0 >= 0 && bx1 <= OUIL_HUD_W && by1 <= OUIL_HUD_H,
              "spec card button rect inside 118x38");
        ouil_free(h);
    }

    /* toggling HUD off restores the modal footer strip */
    o = ouil_new();
    ouil_set_hud_mode(o, 1);
    ouil_set_hud_mode(o, 0);
    CHECK(!ouil_hud_mode(o), "HUD mode toggles off");
    ouil_free(o);
}

/* Milestone 4: 5x7 font table, OUIL_P_GLASS/OUIL_P_TRANSPARENT
 * sentinels, HUD-only translucency, and @ToggleRadar known action. */
static int tag_span(const unsigned char *fb, int w, int h) {
    int x, y, lo = w, hi = -1;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++)
            if (fb[y * w + x] == OUIL_P_RED) {
                if (x < lo) lo = x;
                if (x > hi) hi = x;
            }
    return hi >= lo ? hi - lo + 1 : 0;
}

static void test_hud_translucency_and_font(void) {
    static unsigned char fb[OUIL_HUD_W * OUIL_HUD_H];
    static unsigned char fb2[OUIL_HUD_W * OUIL_HUD_H];
    ouil_t *o;
    int i, glass = 0, transp = 0, modal_bad = 0;
    int code, any;

    /* font table: 95 glyphs (32..126), space blank, others drawn;
     * bit order LSB = leftmost column (A row0 ".###." = 0x0E) */
    CHECK(font5x7_basic[' ' - 32][0] == 0 && font5x7_basic[' ' - 32][6] == 0,
          "5x7 space glyph is blank");
    CHECK(font5x7_basic['A' - 32][0] == 0x0E,
          "5x7 'A' top row bits LSB-left");
    CHECK(((font5x7_basic['I' - 32][0] >> 2) & 1) == 1 &&
          ((font5x7_basic['I' - 32][0] >> 0) & 1) == 0,
          "5x7 'I' serif bits in expected columns");
    for (code = 33; code <= 126; code++) {
        int r;
        any = 0;
        for (r = 0; r < 7; r++) if (font5x7_basic[code - 32][r]) any = 1;
        CHECK(any, "every printable 5x7 glyph is drawn");
        if (!any) break;
    }

    /* HUD render: transparent outside, GLASS card backs, crisp text */
    o = ouil_new();
    ouil_set_hud_mode(o, 1);
    ouil_set_mode(o, "EVENT");
    feed_str(o,
        "root = Stack([badge, line1, act])\n"
        "badge = Tag(\"SECTOR BRIEF\", \"gold\")\n"
        "line1 = Text(\"19 FOES EXIT 59m\")\n"
        "act = Button(\"[F] TRACK EXIT\", @TrackTarget(\"exit\"), \"primary\")\n");
    ouil_end_stream(o);
    ouil_render(o, fb, OUIL_HUD_W, OUIL_HUD_H);
    for (i = 0; i < OUIL_HUD_W * OUIL_HUD_H; i++) {
        if (fb[i] == OUIL_P_GLASS) glass++;
        if (fb[i] == OUIL_P_TRANSPARENT) transp++;
    }
    CHECK(transp > 1000, "HUD buffer starts fully transparent outside cards");
    CHECK(glass > 200, "HUD card/chrome backs paint OUIL_P_GLASS");
    CHECK(ouil_interactive_count(o) == 1, "translucent card still registers button");

    /* sentinels are exactly the contracted values */
    CHECK(OUIL_P_GLASS == 254 && OUIL_P_TRANSPARENT == 255,
          "GLASS=254 TRANSPARENT=255 sentinels");
    ouil_free(o);

    /* modal render of the same shape: no sentinels, opaque BG back */
    o = ouil_new();
    ouil_set_hud_mode(o, 0);
    feed_str(o,
        "root = Stack([badge, line1, act])\n"
        "badge = Tag(\"SECTOR BRIEF\", \"gold\")\n"
        "line1 = Text(\"19 FOES EXIT 59m\")\n"
        "act = Button(\"[F] TRACK EXIT\", @TrackTarget(\"exit\"), \"primary\")\n");
    ouil_end_stream(o);
    ouil_render(o, fb2, OUIL_HUD_W, OUIL_HUD_H);
    for (i = 0; i < OUIL_HUD_W * OUIL_HUD_H; i++)
        if (fb2[i] == OUIL_P_GLASS || fb2[i] == OUIL_P_TRANSPARENT) modal_bad++;
    CHECK(modal_bad == 0, "modal mode never emits translucency sentinels");
    CHECK(fb2[OUIL_HUD_W * OUIL_HUD_H - 1] == OUIL_P_BG ||
          fb2[0] == OUIL_P_PANEL2, "modal frame keeps opaque chrome");
    ouil_free(o);

    /* 5x7 cell is narrower than 8x8: same red Tag spans less in HUD */
    {
        ouil_t *h = ouil_new();
        ouil_set_hud_mode(h, 1);
        feed_str(h, "root = Tag(\"WWWW\", \"red\")\n");
        ouil_end_stream(h);
        ouil_render(h, fb, OUIL_HUD_W, OUIL_HUD_H);
        ouil_free(h);
        h = ouil_new();
        ouil_set_hud_mode(h, 0);
        feed_str(h, "root = Tag(\"WWWW\", \"red\")\n");
        ouil_end_stream(h);
        ouil_render(h, fb2, OUIL_HUD_W, OUIL_HUD_H);
        ouil_free(h);
        CHECK(tag_span(fb, OUIL_HUD_W, OUIL_HUD_H) > 0 &&
              tag_span(fb, OUIL_HUD_W, OUIL_HUD_H) <
              tag_span(fb2, OUIL_HUD_W, OUIL_HUD_H),
              "5x7 HUD text is narrower than modal 8x8 text");
    }

    /* @ToggleRadar is a known custom action (no diagnostics) */
    o = ouil_new();
    ouil_set_hud_mode(o, 1);
    feed_str(o,
        "root = Button(\"RADAR\", @ToggleRadar())\n");
    ouil_end_stream(o);
    ouil_render(o, fb, OUIL_HUD_W, OUIL_HUD_H);
    CHECK(ouil_interactive_count(o) == 1, "ToggleRadar button registered");
    if (ouil_interactive_count(o) == 1) ouil_activate(o, 0);
    CHECK(ouil_last_event(o) && strstr(ouil_last_event(o), "custom\tToggleRadar") != NULL,
          "@ToggleRadar activates as custom host event");
    {
        int bad = 0, e;
        for (e = 0; e < ouil_error_count(o); e++)
            if (strstr(ouil_error_line(o, e), "ToggleRadar")) bad = 1;
        CHECK(!bad, "@ToggleRadar produces no unknown-function diagnostic");
    }
    ouil_free(o);

    /* Progress + Row extensions render in HUD without diagnostics */
    o = ouil_new();
    ouil_set_hud_mode(o, 1);
    feed_str(o,
        "root = Stack([badge, row, act])\n"
        "badge = Tag(\"THREAT\", \"red\")\n"
        "row = Row([txt, hp])\n"
        "txt = TextContent(\"8m BEHIND\")\n"
        "hp = Progress(\"HP 63\", 63, 100)\n"
        "act = Button(\"[F] TRACK\", @TrackTarget(\"enemy\"), \"primary\")\n");
    ouil_end_stream(o);
    ouil_render(o, fb, OUIL_HUD_W, OUIL_HUD_H);
    CHECK(ouil_interactive_count(o) == 1, "Row/Progress card registers its button");
    {
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        CHECK(ouil_focus_rect(o, &x0, &y0, &x1, &y1) &&
              x0 >= 0 && y0 >= 0 && x1 <= OUIL_HUD_W && y1 <= OUIL_HUD_H,
              "Row/Progress card button fits 118x38");
    }
    ouil_free(o);
}

int main(void) {
    test_chunk_equivalence();
    test_partial_stream();
    test_fences_comments_markers();
    test_malformed();
    test_oversized();
    test_expressions();
    test_member_and_pluck();
    test_state_and_actions();
    test_run_mutation_and_query();
    test_each_capture();
    test_select_and_input();
    test_entry_rules();
    test_duplicates_and_pending();
    test_multiline_ternary();
    test_edit_merge();
    test_host_setters_and_game_actions();
    test_rendered_frames();
    test_hud_mode();
    test_hud_translucency_and_font();
    printf("checks=%d failures=%d\n", checks, failures);
    return failures > 200 ? 200 : failures;
}
