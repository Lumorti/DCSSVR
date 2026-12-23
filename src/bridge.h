// The only interface between the Crawl engine thread and the VR front end.
// Deliberately includes neither Crawl nor StereoKit headers.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace bridge
{

// Same order as Crawl's TextureID.
enum Atlas : uint8_t
{
    ATLAS_FLOOR, ATLAS_WALL, ATLAS_FEAT, ATLAS_PLAYER, ATLAS_MAIN, ATLAS_GUI,
    ATLAS_ICONS, ATLAS_COUNT
};

// One sprite. Positions are pixels in a 32x32 cell, y down (tall sprites have
// negative y). Texture coordinates are atlas pixels.
struct Quad
{
    uint8_t atlas;
    float x0, y0, x1, y1;
    float u0, v0, u1, v1;
};

struct Cell
{
    bool known = false;   // the player has seen or mapped this cell
    bool visible = false; // currently in line of sight
    bool block = false;   // draw as a full-height cube (walls, closed doors)
    std::vector<Quad> surface; // floor layers, or cube sides if block
    std::vector<Quad> upright; // altars, statues, trees, ...
    std::vector<Quad> actor;   // monster or item
    std::vector<Quad> cloud;
};

struct Glyph
{
    char32_t ch = U' ';
    uint8_t fg = 7, bg = 0;
};

struct Rect { int x = 0, y = 0, w = 0, h = 0; };

// Everything the front end may know about the game. Immutable once published.
struct Snapshot
{
    bool in_game = false;   // a dungeon exists to draw
    bool in_menu = true;    // a menu or prompt covers the dungeon view
    bool can_act = false;   // Crawl is waiting for a normal game command

    int level_id = -1;      // changes whenever the player changes level
    int origin_x = 0, origin_y = 0; // dungeon coordinates of cells[0]
    int size = 0;                   // cells is size * size, row-major
    int player_x = 0, player_y = 0;
    std::vector<Cell> cells;

    int cols = 0, rows = 0;
    std::vector<Glyph> text;        // Crawl's whole terminal screen
    Rect hud, messages;             // regions of the terminal
};

enum Key : int
{
    KEY_UP = 0x110000, KEY_DOWN, KEY_LEFT, KEY_RIGHT, // beyond Unicode
    KEY_ENTER = '\r', KEY_ESCAPE = 27, KEY_BACKSPACE = 8, KEY_TAB = 9
};

// Start Crawl on its own thread.
void start(const std::vector<std::string> &args);

// Queue a key press for Crawl: a character or a Key value.
void send_key(int key);

// Latest published snapshot, or null before the first one.
std::shared_ptr<const Snapshot> latest();

// Ask Crawl to save and exit, as if its terminal had closed.
void request_quit();

// True once Crawl has finished and the process may exit.
bool finished();

} // namespace bridge
