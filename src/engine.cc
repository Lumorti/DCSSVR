// Crawl-side half of the bridge. Replaces Crawl's curses console (libunix.cc)
// and publishes snapshots of the game whenever Crawl draws or waits for input.
// Everything here runs on the Crawl thread unless marked otherwise.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "AppHdr.h"

#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <pthread.h>
#include <unistd.h>

#include "cio.h"
#include "colour.h"
#include "env.h"
#include "libutil.h"
#include "map-knowledge.h"
#include "player.h"
#include "state.h"
#include "terrain.h"
#include "tile-env.h"
#include "tilecell.h"
#include "tiledoll.h"
#include "tilemcache.h"
#include "tilepick.h"
#include "tiles-build-specific.h"
#include "tileview.h"
#include "ui.h"
#include "unicode.h"
#include "view.h"
#include "viewgeom.h"
#include "rltiles/tiledef-dngn.h"
#include "rltiles/tiledef-icons.h"
#include "rltiles/tiledef-main.h"
#include "rltiles/tiledef-player.h"

#include "bridge.h"

int crawl_main(int argc, char *argv[]); // main() of main.cc, renamed

using bridge::Cell;
using bridge::Glyph;
using bridge::Quad;
using bridge::Snapshot;

////////////////////////////////////////////////////////////////////////////
// State shared between threads

static std::mutex g_mutex;
static std::condition_variable g_key_ready;
static std::deque<int> g_keys;                     // guarded by g_mutex
static std::shared_ptr<const Snapshot> g_snapshot; // guarded by g_mutex
static std::atomic<bool> g_quit_requested(false);
static std::atomic<bool> g_finished(false);
static pthread_t g_thread;
static vector<string> g_args;

////////////////////////////////////////////////////////////////////////////
// Terminal grid

static const int COLS = 100;
static const int ROWS = 32;
static Glyph s_grid[ROWS][COLS];
static int s_x = 1, s_y = 1; // 1-based, as Crawl expects
static int s_fg = LIGHTGREY, s_bg = BLACK;
static bool s_cursor = true;

static void _clear_grid()
{
    for (int y = 0; y < ROWS; ++y)
        for (int x = 0; x < COLS; ++x)
            s_grid[y][x] = Glyph();
}

////////////////////////////////////////////////////////////////////////////
// Building snapshots

// How far around the player to export, in cells.
static const int EXPORT_RADIUS = 20;

// TilesFramework keeps the last drawn view in a protected member.
struct TilesAccess : public TilesFramework
{
    static const screen_cell_t &drawn_cell(const coord_def &gc)
    {
        return (tiles.*(&TilesAccess::m_next_view))(gc);
    }
};

static const tile_info &_tile_info(tileidx_t idx, TextureID tex)
{
    switch (tex)
    {
    case TEX_FLOOR:
    case TEX_WALL:
    case TEX_FEAT:   return tile_dngn_info(idx);
    case TEX_PLAYER: return tile_player_info(idx);
    case TEX_ICONS:  return tile_icons_info(idx);
    default:         return tile_main_info(idx);
    }
}

// Same placement rules as TilesTexture::get_coords().
static void _add_tile(vector<Quad> &out, tileidx_t idx, int ofs_x = 0,
                      int ofs_y = 0, int ymax = -1)
{
    if (!idx || idx >= TILEI_ICONS_MAX)
        return;
    const TextureID tex = get_tile_texture(idx);
    if (tex == TEX_GUI)
        return;

    const tile_info &inf = _tile_info(idx, tex);
    const int left = ofs_x + inf.offset_x + TILE_X / 2 - inf.width / 2;
    const int top = ofs_y + inf.offset_y + TILE_Y - inf.height;
    const int full_bottom = top + inf.ey - inf.sy;
    const int bottom = ymax >= 0 ? min(ymax, full_bottom) : full_bottom;
    if (top >= bottom)
        return;

    Quad q;
    q.atlas = tex;
    q.x0 = left;
    q.x1 = left + inf.ex - inf.sx;
    q.y0 = top;
    q.y1 = bottom;
    q.u0 = inf.sx;
    q.u1 = inf.ex;
    q.v0 = inf.sy;
    q.v1 = inf.ey + bottom - full_bottom;
    out.push_back(q);
}

static void _add_foreground(vector<Quad> &out, tile_with_flags_t fg)
{
    const tileidx_t idx = fg.tile();
    if (idx >= TILEP_MCACHE_START)
    {
        const mcache_entry *entry = mcache.get(idx);
        if (!entry)
        {
            _add_tile(out, TILEP_MONS_UNKNOWN);
            return;
        }
        if (const dolls_data *doll = entry->doll())
        {
            vector<tile_def> parts;
            pack_tilep_set(parts, *doll);
            for (const tile_def &part : parts)
                _add_tile(out, part.tile, 0, 0, part.ymax);
        }
        tile_draw_info dinfo[mcache_entry::MAX_INFO_COUNT];
        const int count = entry->info(&dinfo[0]);
        for (int i = 0; i < count; ++i)
            _add_tile(out, dinfo[i].idx, dinfo[i].ofs_x, dinfo[i].ofs_y);
        return;
    }

    if (idx && idx < TILEP_PLAYER_MAX && get_tile_texture(idx) == TEX_DEFAULT)
        _add_tile(out, tileidx_known_base_item(idx));
    _add_tile(out, idx);
}

static bool _stands_upright(dungeon_feature_type feat)
{
    return feat_is_altar(feat) || feat_is_statuelike(feat)
           || feat_is_tree(feat) || feat_is_fountain(feat)
           || feat_is_gate(feat) || feat_is_branch_entrance(feat)
           || feat_is_portal_entrance(feat) || feat == DNGN_ENTER_SHOP;
}

static void _export_cell(const coord_def &gc, Cell &out)
{
    // map_knowledge, never env.grid: the latter would leak unseen terrain.
    const map_cell &know = env.map_knowledge(gc);
    if (!know.known())
        return;

    packed_cell cell;
    if (crawl_view.in_viewport_g(gc))
        cell = TilesAccess::drawn_cell(gc).tile;
    else
    {
        cell.bg = tile_env.bk_bg(gc);
        cell.fg = tile_env.bk_fg(gc);
        cell.cloud = tile_env.bk_cloud(gc);
        cell.flv = tile_env.flv(gc);
    }

    const dungeon_feature_type feat = know.feat();
    const tileidx_t bg = cell.bg.tile();
    out.known = true;
    out.visible = know.visible();
    out.block = feat_is_wall(feat) || feat_is_closed_door(feat);

    if (out.block)
    {
        // Doors are drawn over a wall rather than see-through.
        if (feat_is_closed_door(feat))
            _add_tile(out.surface, cell.flv.wall);
        _add_tile(out.surface, bg);
    }
    else
    {
        const bool upright = _stands_upright(feat);
        if (bg >= TILE_DNGN_FIRST_TRANSPARENT || upright)
            _add_tile(out.surface, cell.flv.floor);
        _add_tile(upright ? out.upright : out.surface, bg);
        for (int i = 0; i < cell.num_dngn_overlay; ++i)
            if (cell.dngn_overlay[i] < TILE_DNGN_MAX)
                _add_tile(out.surface, cell.dngn_overlay[i]);
    }

    // First person: never draw the player.
    if (gc != you.pos() || !you.on_current_level)
        _add_foreground(out.actor, cell.fg);

    _add_tile(out.cloud, cell.cloud);
}

static void _publish(bool waiting)
{
    auto snap = std::make_shared<Snapshot>();

    snap->cols = COLS;
    snap->rows = ROWS;
    snap->text.assign(&s_grid[0][0], &s_grid[0][0] + ROWS * COLS);

    snap->in_game = crawl_state.game_started && crawl_state.need_save
                    && in_bounds(you.pos());
    snap->in_menu = !snap->in_game || ui::has_layout();
    snap->can_act = waiting && crawl_state.waiting_for_command;

    if (snap->in_game)
    {
        snap->hud.x = crawl_view.hudp.x - 1;
        snap->hud.y = crawl_view.hudp.y - 1;
        snap->hud.w = crawl_view.hudsz.x;
        snap->hud.h = crawl_view.hudsz.y;
        snap->messages.x = crawl_view.msgp.x - 1;
        snap->messages.y = crawl_view.msgp.y - 1;
        snap->messages.w = crawl_view.msgsz.x;
        snap->messages.h = crawl_view.msgsz.y;

        snap->level_id = you.where_are_you * 100 + you.depth;
        snap->size = 2 * EXPORT_RADIUS + 1;
        snap->player_x = you.pos().x;
        snap->player_y = you.pos().y;
        snap->origin_x = you.pos().x - EXPORT_RADIUS;
        snap->origin_y = you.pos().y - EXPORT_RADIUS;
        snap->cells.resize(snap->size * snap->size);
        for (int y = 0; y < snap->size; ++y)
            for (int x = 0; x < snap->size; ++x)
            {
                const coord_def gc(snap->origin_x + x, snap->origin_y + y);
                if (map_bounds(gc))
                    _export_cell(gc, snap->cells[y * snap->size + x]);
            }
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    g_snapshot = snap;
}

////////////////////////////////////////////////////////////////////////////
// Crawl's console interface (see libunix.cc / libconsole.h)

static bool s_headless = false;
bool in_headless_mode() { return s_headless; }
void enter_headless_mode() { s_headless = true; }

void console_startup()
{
    _clear_grid();
    crawl_view.init_geometry();
    ui::resize(crawl_view.termsz.x, crawl_view.termsz.y);
    tiles.resize();
}

void console_shutdown() {}
void set_mouse_enabled(bool) {}

lib_display_info::lib_display_info()
    : type("VR"), term("N/A"), fg_colors(16), bg_colors(16)
{
}

int get_number_of_lines() { return ROWS; }
int get_number_of_cols() { return COLS; }
int num_to_lines(int num) { return num; }

void putwch(char32_t chr)
{
    if (!chr)
        chr = ' ';
    const int width = wcwidth(chr);
    if (width <= 0)
        return;
    if (s_x > COLS)
    {
        if (s_y >= ROWS)
            return;
        s_x = 1;
        ++s_y;
    }
    if (s_x >= 1 && s_y >= 1 && s_y <= ROWS)
    {
        Glyph &g = s_grid[s_y - 1][s_x - 1];
        g.ch = chr;
        g.fg = s_fg;
        g.bg = s_bg;
    }
    s_x += width;
}

void cprintf(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    const string text = vmake_stringf(format, args);
    va_end(args);

    char32_t c;
    const char *p = text.c_str();
    while (int len = utf8towc(&c, p))
    {
        p += len;
        if (c == '\n')
        {
            s_x = 1;
            s_y = min(s_y + 1, ROWS);
        }
        else
            putwch(c);
    }
}

void puttext(int x1, int y1, const crawl_view_buffer &vbuf)
{
    const screen_cell_t *cell = vbuf;
    const coord_def size = vbuf.size();
    for (int y = 0; y < size.y; ++y)
    {
        cgotoxy(x1, y1 + y);
        for (int x = 0; x < size.x; ++x, ++cell)
            put_colour_ch(cell->colour, cell->glyph);
    }
}

void update_screen()
{
    tiles.set_need_redraw();
}

void clear_to_end_of_line()
{
    if (s_y >= 1 && s_y <= ROWS)
        for (int x = max(s_x, 1); x <= COLS; ++x)
            s_grid[s_y - 1][x - 1] = Glyph();
}

void clrscr_sys()
{
    s_fg = LIGHTGREY;
    s_bg = BLACK;
    _clear_grid();
    s_x = s_y = 1;
}

void gotoxy_sys(int x, int y)
{
    s_x = x;
    s_y = y;
}

int wherex() { return s_x; }
int wherey() { return s_y; }

// Colours may carry flags such as COLFLAG_FRIEND_MONSTER, or be "elemental".
void textcolour(int col) { s_fg = element_colour(col & 0xFF) & 0xF; }
void textbackground(int col) { s_bg = element_colour(col & 0xFF) & 0xF; }
COLOURS default_hover_colour() { return DARKGREY; }

void set_cursor_enabled(bool enabled) { s_cursor = enabled; }
bool is_cursor_enabled() { return s_cursor; }
void fakecursorxy(int x, int y)
{
    gotoxy_sys(x, y);
    if (x >= 1 && x <= COLS && y >= 1 && y <= ROWS)
        std::swap(s_grid[y - 1][x - 1].fg, s_grid[y - 1][x - 1].bg);
    set_cursor_region(GOTO_CRT);
}

void delay(unsigned int ms)
{
    if (crawl_state.disables[DIS_DELAY] || g_quit_requested)
        return;
    if (ms)
    {
        _publish(false);
        usleep(ms * 1000);
    }
}

bool kbhit()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return !g_keys.empty();
}

static int _to_crawl_key(int key)
{
    switch (key)
    {
    case bridge::KEY_UP:        return CK_UP;
    case bridge::KEY_DOWN:      return CK_DOWN;
    case bridge::KEY_LEFT:      return CK_LEFT;
    case bridge::KEY_RIGHT:     return CK_RIGHT;
    case bridge::KEY_ENTER:     return CK_ENTER;
    case bridge::KEY_BACKSPACE: return CK_BKSP;
    default:                    return key;
    }
}

int getch_ck()
{
    _publish(true);

    std::unique_lock<std::mutex> lock(g_mutex);
    g_key_ready.wait(lock, [] { return !g_keys.empty() || g_quit_requested; });
    if (g_quit_requested)
    {
        // Crawl saves and exits by itself once it notices a hangup.
        crawl_state.seen_hups = 1;
        return ESCAPE;
    }
    const int key = g_keys.front();
    g_keys.pop_front();
    return _to_crawl_key(key);
}

////////////////////////////////////////////////////////////////////////////
// Thread and process lifetime

// Crawl ends by calling exit(), which would tear down the process under the
// renderer. The linker redirects those calls here (-Wl,--wrap=exit).
extern "C" void __real_exit(int code) __attribute__((noreturn));
extern "C" void __wrap_exit(int code) __attribute__((noreturn));
extern "C" void __wrap_exit(int code)
{
    if (!g_args.empty() && pthread_equal(pthread_self(), g_thread))
    {
        g_finished = true;
        while (true)
            pause();
    }
    __real_exit(code);
}

static void *_crawl_thread(void *)
{
    g_thread = pthread_self();
    vector<char *> argv;
    for (string &arg : g_args)
        argv.push_back(&arg[0]);
    argv.push_back(nullptr);
    crawl_main(argv.size() - 1, argv.data());
    g_finished = true;
    return nullptr;
}

void bridge::start(const std::vector<std::string> &args)
{
    g_args = args;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16 * 1024 * 1024);
    pthread_t thread;
    if (pthread_create(&thread, &attr, _crawl_thread, nullptr))
    {
        fprintf(stderr, "Could not start the Crawl thread.\n");
        abort();
    }
    pthread_attr_destroy(&attr);
    pthread_detach(thread);
}

void bridge::send_key(int key)
{
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_keys.push_back(key);
    }
    g_key_ready.notify_one();
}

std::shared_ptr<const Snapshot> bridge::latest()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_snapshot;
}

void bridge::request_quit()
{
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_quit_requested = true;
    }
    g_key_ready.notify_one();
}

bool bridge::finished() { return g_finished; }
