#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <errno.h>
#include <time.h>
#include "config.h"
#include "dungeon.h"
#include "util.h"
#include "ui.h"
#include "player.h"
#include "caps.h"
#include "term.h"
#include "render.h"
#include "rng.h"
#include "platform.h"
#include "autosave.h"
#include "battle.h"
#include "gacha.h"

#define VIEW_HEIGHT 24
#define MSG_LEN 128

static void msgf(char *dst, const char *fmt, ...);

/* ======================================================================
 *  Small math / hashing helpers
 * ==================================================================== */

/* Division that rounds toward negative infinity (b must be positive). */
static int flooredDivide(int a, int b)
{
    int q = a / b;
    if (a % b != 0 && a < 0) q--;
    return q;
}

static int flooredModulo(int a, int b)
{
    int r = a % b;
    return r < 0 ? r + b : r;
}

/* Stateless coordinate hash: same (seed, x, y) always gives the same word. */
unsigned int cellHash(unsigned int seed, int x, int y)
{
    unsigned int h = seed + 0x6D2B79F5u;

    h ^= (unsigned int)x * 0x85EBCA6Bu;
    h = (h << 13) | (h >> 19);
    h ^= (unsigned int)y * 0xC2B2AE35u;
    h *= 0x27D4EB2Fu;
    h ^= h >> 15;
    h *= 0x165667B1u;
    h ^= h >> 13;
    return h;
}

/* Hash with a purpose tag mixed in, so unrelated rolls on one chunk differ. */
static unsigned int saltedHash(unsigned int seed, int a, int b, unsigned int salt)
{
    return cellHash(seed ^ (0x7FEB352Du * salt), a, b);
}

/* Per-chunk percentage roll for one kind of content. Deciding per chunk (not
   per cell) keeps the odds independent of how much floor a chunk contains. */
static int chunkRolls(unsigned int seed, int cx, int cy, int kind, int pct)
{
    return (int)(saltedHash(seed, cx, cy, 100u + (unsigned int)kind) % 100u) < pct;
}

/* ======================================================================
 *  Chunk terrain
 * ==================================================================== */

#define CHUNK_CELLS   (CHUNK_SIZE * CHUNK_SIZE)
#define CHUNK_SLOTS   (CACHED_CHUNKS * CACHED_CHUNKS)
#define LATTICE       (CHUNK_SIZE / 2)
#define DOOR_COUNT    8
#define MAX_PROPS     3
#define TREASURE_ODDS 83u    /* roughly one loose '$' per this many floor cells */

enum { SIDE_W = 0, SIDE_E = 1, SIDE_N = 2, SIDE_S = 3 };

typedef struct {
    int valid;
    unsigned int seed;
    int cx, cy;
    char cell[CHUNK_SIZE][CHUNK_SIZE];     /* [y][x]: '#' wall, '.' floor */
    int propCount;
    int propLx[MAX_PROPS], propLy[MAX_PROPS];
    char propMark[MAX_PROPS];
} ChunkMap;

/* One slot per chunk coordinate modulo the cache width. Any block of
   CACHED_CHUNKS consecutive chunks therefore maps to distinct slots. */
static ChunkMap chunkCache[CHUNK_SLOTS];

static void digRow(char g[][CHUNK_SIZE], int y, int xa, int xb)
{
    int x;
    if (xa > xb) { int t = xa; xa = xb; xb = t; }
    for (x = xa; x <= xb; x++) g[y][x] = '.';
}

static void digCol(char g[][CHUNK_SIZE], int x, int ya, int yb)
{
    int y;
    if (ya > yb) { int t = ya; ya = yb; yb = t; }
    for (y = ya; y <= yb; y++) g[y][x] = '.';
}

static void digBox(char g[][CHUNK_SIZE], int xa, int ya, int xb, int yb)
{
    int y;
    for (y = ya; y <= yb; y++) digRow(g, y, xa, xb);
}

/* Door position along one side of a chunk. The hash key is built from the
   shared edge, so both chunks touching that edge pick the same cell. The
   result stays in 1..CHUNK_SIZE-3 so a second, adjacent door cell always fits. */
static int doorOnSide(unsigned int seed, int cx, int cy, int side)
{
    unsigned int r;
    if (side == SIDE_W || side == SIDE_E)
        r = saltedHash(seed, 2 * cx + (side == SIDE_E ? 1 : -1), cy, 17u);
    else
        r = saltedHash(seed, cx, 2 * cy + (side == SIDE_S ? 1 : -1), 19u);
    return 1 + (int)(r % (unsigned int)(CHUNK_SIZE - 3));
}

/* Variant 0: perfect maze by randomised depth-first carving on the odd
   lattice, started from a hashed cell, then a few walls knocked out so the
   maze has loops instead of a single route. */
static void growMaze(unsigned int seed, int cx, int cy, char g[][CHUNK_SIZE])
{
    static const int stepX[4] = { 1, 0, -1, 0 };
    static const int stepY[4] = { 0, 1, 0, -1 };
    unsigned char visited[LATTICE][LATTICE];
    int path[LATTICE * LATTICE][2];
    int depth = 0, i, j;
    int bx = cx * CHUNK_SIZE, by = cy * CHUNK_SIZE;
    unsigned int s = saltedHash(seed, cx, cy, 29u);

    memset(visited, 0, sizeof visited);
    path[0][0] = (int)(s % (unsigned int)LATTICE);
    path[0][1] = (int)((s >> 8) % (unsigned int)LATTICE);
    visited[path[0][1]][path[0][0]] = 1;
    g[1 + 2 * path[0][1]][1 + 2 * path[0][0]] = '.';

    while (depth >= 0) {
        int px = path[depth][0], py = path[depth][1];
        int options[4], n = 0, d, pick, nx, ny;

        for (d = 0; d < 4; d++) {
            nx = px + stepX[d];
            ny = py + stepY[d];
            if (nx < 0 || ny < 0 || nx >= LATTICE || ny >= LATTICE) continue;
            if (!visited[ny][nx]) options[n++] = d;
        }
        if (n == 0) {
            depth--;
            continue;
        }
        pick = options[saltedHash(seed, bx + px, by + py, 23u) % (unsigned int)n];
        nx = px + stepX[pick];
        ny = py + stepY[pick];
        visited[ny][nx] = 1;
        g[1 + 2 * py + stepY[pick]][1 + 2 * px + stepX[pick]] = '.';
        g[1 + 2 * ny][1 + 2 * nx] = '.';
        depth++;
        path[depth][0] = nx;
        path[depth][1] = ny;
    }

    for (j = 0; j < LATTICE; j++) {
        for (i = 0; i < LATTICE; i++) {
            int wx = 2 + 2 * i, wy = 1 + 2 * j;       /* wall east of (i,j) */
            int sx = 1 + 2 * i, sy = 2 + 2 * j;       /* wall south of (i,j) */
            if (i + 1 < LATTICE && g[wy][wx] == '#'
                && saltedHash(seed, bx + wx, by + wy, 43u) % 9u == 0u)
                g[wy][wx] = '.';
            if (j + 1 < LATTICE && g[sy][sx] == '#'
                && saltedHash(seed, bx + sx, by + sy, 47u) % 9u == 0u)
                g[sy][sx] = '.';
        }
    }
}

/* Variant 1: four chambers, one per quadrant, each with its own hashed size
   and offset. Doors between them come from the stitching pass. */
static void layChambers(unsigned int seed, int cx, int cy, char g[][CHUNK_SIZE])
{
    const int half = CHUNK_SIZE / 2;
    const int avail = half - 2;               /* usable cells per quadrant axis */
    int qx, qy;
    int bx = cx * CHUNK_SIZE, by = cy * CHUNK_SIZE;

    for (qy = 0; qy < 2; qy++) {
        for (qx = 0; qx < 2; qx++) {
            unsigned int r = saltedHash(seed, bx + qx * half, by + qy * half, 31u);
            int w = 3 + (int)(r % (unsigned int)(avail - 2));
            int h = 3 + (int)((r >> 5) % (unsigned int)(avail - 2));
            int ox = (int)((r >> 10) % (unsigned int)(avail - w + 1));
            int oy = (int)((r >> 15) % (unsigned int)(avail - h + 1));
            int x0 = qx * half + 1 + ox, y0 = qy * half + 1 + oy;
            digBox(g, x0, y0, x0 + w - 1, y0 + h - 1);
        }
    }
}

static int wallNeighbours(char g[][CHUNK_SIZE], int x, int y)
{
    int dx, dy, count = 0;
    for (dy = -1; dy <= 1; dy++)
        for (dx = -1; dx <= 1; dx++) {
            int nx = x + dx, ny = y + dy;
            if (dx == 0 && dy == 0) continue;
            if (nx < 0 || ny < 0 || nx >= CHUNK_SIZE || ny >= CHUNK_SIZE) continue;
            if (g[ny][nx] == '#') count++;      /* off-chunk counts as open */
        }
    return count;
}

/* Variant 2: cellular-automaton cave. Hashed noise, then two smoothing passes. */
static void growCave(unsigned int seed, int cx, int cy, char g[][CHUNK_SIZE])
{
    char scratch[CHUNK_SIZE][CHUNK_SIZE];
    int pass, x, y;
    int bx = cx * CHUNK_SIZE, by = cy * CHUNK_SIZE;

    for (y = 0; y < CHUNK_SIZE; y++)
        for (x = 0; x < CHUNK_SIZE; x++)
            g[y][x] = (saltedHash(seed, bx + x, by + y, 59u) % 100u < 47u) ? '#' : '.';
    for (pass = 0; pass < 2; pass++) {
        for (y = 0; y < CHUNK_SIZE; y++)
            for (x = 0; x < CHUNK_SIZE; x++)
                scratch[y][x] = wallNeighbours(g, x, y) >= 5 ? '#' : '.';
        memcpy(g, scratch, sizeof scratch);
    }
}

/* Variant 3: an open hall with pillars on a loose grid. Each grid point may
   hold a single pillar, a double-wide one, or nothing. */
static void raiseColonnade(unsigned int seed, int cx, int cy, char g[][CHUNK_SIZE])
{
    int bx = cx * CHUNK_SIZE, by = cy * CHUNK_SIZE;
    unsigned int shift = saltedHash(seed, cx, cy, 41u);
    int x, y;

    digBox(g, 0, 0, CHUNK_SIZE - 1, CHUNK_SIZE - 1);
    for (y = 2 + (int)(shift % 2u); y < CHUNK_SIZE - 2; y += 4) {
        for (x = 2 + (int)((shift >> 3) % 2u); x < CHUNK_SIZE - 3; x += 4) {
            unsigned int r = saltedHash(seed, bx + x, by + y, 53u);
            if (r % 5u == 0u) continue;
            g[y][x] = '#';
            if ((r >> 7) & 1u) g[y][x + 1] = '#';
        }
    }
}

/* Marks every floor cell reachable from the chunk centre. */
static void floodFromCentre(char g[][CHUNK_SIZE], unsigned char reach[][CHUNK_SIZE])
{
    static const int ox[4] = { 0, 1, 0, -1 };
    static const int oy[4] = { -1, 0, 1, 0 };
    int qx[CHUNK_CELLS], qy[CHUNK_CELLS];
    int head = 0, tail = 0, mid = CHUNK_SIZE / 2;

    memset(reach, 0, CHUNK_CELLS);
    reach[mid][mid] = 1;
    qx[tail] = mid;
    qy[tail] = mid;
    tail++;
    while (head < tail) {
        int x = qx[head], y = qy[head], d;
        head++;
        for (d = 0; d < 4; d++) {
            int nx = x + ox[d], ny = y + oy[d];
            if (nx < 0 || ny < 0 || nx >= CHUNK_SIZE || ny >= CHUNK_SIZE) continue;
            if (reach[ny][nx] || g[ny][nx] == '#') continue;
            reach[ny][nx] = 1;
            qx[tail] = nx;
            qy[tail] = ny;
            tail++;
        }
    }
}

/* Makes the chunk one connected region: every door gets an L-shaped tunnel to
   the centre if it was cut off, and whatever is still sealed off afterwards is
   filled back in as wall. */
static void stitchChunk(char g[][CHUNK_SIZE], const int doorX[DOOR_COUNT],
                        const int doorY[DOOR_COUNT], int forceOrigin)
{
    unsigned char reach[CHUNK_SIZE][CHUNK_SIZE];
    const int mid = CHUNK_SIZE / 2;
    int k, x, y;

    g[mid][mid] = '.';
    floodFromCentre(g, reach);

    for (k = 0; k < DOOR_COUNT; k++) {
        int dx = doorX[k], dy = doorY[k];
        if (reach[dy][dx]) continue;
        if (dx == 0 || dx == CHUNK_SIZE - 1) {
            digRow(g, dy, dx, mid);
            digCol(g, mid, dy, mid);
        } else {
            digCol(g, dx, dy, mid);
            digRow(g, mid, dx, mid);
        }
    }
    /* the world spawn is chunk-local (1,1) of chunk (0,0) */
    if (forceOrigin && !reach[1][1]) {
        digRow(g, 1, 1, mid);
        digCol(g, mid, 1, mid);
    }

    floodFromCentre(g, reach);
    for (y = 0; y < CHUNK_SIZE; y++)
        for (x = 0; x < CHUNK_SIZE; x++)
            if (!reach[y][x]) g[y][x] = '#';
}

/* Picks a floor cell for each kind of content the chunk rolled. Cells are
   searched from a hashed start so the spot is stable but not predictable, and
   no two kinds share a cell. The spawn cell is never used. */
static void placeProps(unsigned int seed, int cx, int cy, ChunkMap *m)
{
    static const struct { int kind; int pct; char mark; } table[MAX_PROPS] = {
        { 1, CHUNK_MONSTER_PCT, 'M' },
        { 2, CHUNK_CHEST_PCT,   'C' },
        { 3, CHUNK_GOLD_PCT,    'G' },
    };
    int t;

    m->propCount = 0;
    for (t = 0; t < MAX_PROPS; t++) {
        int start, i;
        if (!chunkRolls(seed, cx, cy, table[t].kind, table[t].pct)) continue;
        start = (int)(saltedHash(seed, cx, cy, 60u + (unsigned int)table[t].kind)
                      % (unsigned int)CHUNK_CELLS);
        for (i = 0; i < CHUNK_CELLS; i++) {
            int off = (start + i) % CHUNK_CELLS;
            int lx = off % CHUNK_SIZE, ly = off / CHUNK_SIZE;
            int clash = 0, j;
            if (m->cell[ly][lx] == '#') continue;
            if (cx * CHUNK_SIZE + lx == 1 && cy * CHUNK_SIZE + ly == 1) continue;
            for (j = 0; j < m->propCount; j++)
                if (m->propLx[j] == lx && m->propLy[j] == ly) clash = 1;
            if (clash) continue;
            m->propLx[m->propCount] = lx;
            m->propLy[m->propCount] = ly;
            m->propMark[m->propCount] = table[t].mark;
            m->propCount++;
            break;
        }
    }
}

static void buildChunk(unsigned int seed, int cx, int cy, ChunkMap *m)
{
    int doorX[DOOR_COUNT], doorY[DOOR_COUNT], side;
    int roll = (int)(saltedHash(seed, cx, cy, 7u) % 100u);

    memset(m->cell, '#', sizeof m->cell);
    /* weighted pick: maze 30%, chambers 25%, cave 25%, colonnade 20% */
    if (roll < 30)      growMaze(seed, cx, cy, m->cell);
    else if (roll < 55) layChambers(seed, cx, cy, m->cell);
    else if (roll < 80) growCave(seed, cx, cy, m->cell);
    else                raiseColonnade(seed, cx, cy, m->cell);

    /* Two adjacent door cells per side, so a seam between chunks reads as a
       passage rather than a keyhole. */
    for (side = 0; side < 4; side++) {
        int along = doorOnSide(seed, cx, cy, side);
        int slot = side, twin = side + 4;
        switch (side) {
        case SIDE_W: doorX[slot] = 0;              doorY[slot] = along; break;
        case SIDE_E: doorX[slot] = CHUNK_SIZE - 1; doorY[slot] = along; break;
        case SIDE_N: doorX[slot] = along;          doorY[slot] = 0;     break;
        default:     doorX[slot] = along;          doorY[slot] = CHUNK_SIZE - 1; break;
        }
        doorX[twin] = doorX[slot];
        doorY[twin] = doorY[slot];
        if (side == SIDE_W || side == SIDE_E) doorY[twin]++;
        else doorX[twin]++;
    }
    for (side = 0; side < DOOR_COUNT; side++) m->cell[doorY[side]][doorX[side]] = '.';

    stitchChunk(m->cell, doorX, doorY, cx == 0 && cy == 0);
    placeProps(seed, cx, cy, m);
}

/* Cached chunk lookup; a slot holding some other chunk is rebuilt in place. */
static const ChunkMap *fetchChunk(unsigned int seed, int cx, int cy)
{
    ChunkMap *m = &chunkCache[flooredModulo(cx, CACHED_CHUNKS) * CACHED_CHUNKS
                              + flooredModulo(cy, CACHED_CHUNKS)];
    if (!(m->valid && m->seed == seed && m->cx == cx && m->cy == cy)) {
        memset(m, 0, sizeof *m);
        m->valid = 1;
        m->seed = seed;
        m->cx = cx;
        m->cy = cy;
        buildChunk(seed, cx, cy, m);
    }
    return m;
}

/* The world as a pure function of (seed, x, y). Terrain comes from the chunk,
   chunk props (monster, chest, gold pile) from its prop list, and a thin
   sprinkle of loose treasure from the cell hash. */
char dungeonCell(unsigned int seed, int x, int y)
{
    int cx = flooredDivide(x, CHUNK_SIZE), cy = flooredDivide(y, CHUNK_SIZE);
    const ChunkMap *m = fetchChunk(seed, cx, cy);
    int lx = x - cx * CHUNK_SIZE, ly = y - cy * CHUNK_SIZE;
    int i;

    if (m->cell[ly][lx] == '#') return '#';
    if (x == 1 && y == 1) return '.';         /* spawn: never bury a reward here */
    for (i = 0; i < m->propCount; i++)
        if (m->propLx[i] == lx && m->propLy[i] == ly) return m->propMark[i];
    if (saltedHash(seed, x, y, 71u) % TREASURE_ODDS == 0u) return 'T';
    return '.';
}

/* ======================================================================
 *  Cached area, pathfinding
 * ==================================================================== */

static int wasLooted(const DungeonState *st, int x, int y)
{
    int i;
    for (i = 0; i < st->takenCount; i++)
        if (st->taken[i].row == y && st->taken[i].col == x) return 1;
    return 0;
}

static int isPickup(char c)
{
    return c == 'T' || c == 'G' || c == 'C' || c == 'M';
}

/* Re-reads the whole cached window from the world; looted cells become floor. */
static void fillArea(DungeonState *st, char area[][AREA_MAX])
{
    int r, c;
    for (r = 0; r < AREA_MAX; r++) {
        for (c = 0; c < AREA_MAX; c++) {
            int wx = st->originX + c, wy = st->originY + r;
            char tile = dungeonCell(st->seed, wx, wy);
            if (isPickup(tile) && wasLooted(st, wx, wy)) tile = '.';
            area[r][c] = tile;
        }
    }
}

/* Keeps the cached window centred on the camera so every drawn cell has a
   valid index. It only rebuilds when the origin actually moved. */
static void recenterArea(DungeonState *st, char area[][AREA_MAX], int camX, int camY,
                         int vw, int vh)
{
    int left = camX - (AREA_MAX - vw) / 2;
    int top = camY - (AREA_MAX - vh) / 2;

    if (left == st->originX && top == st->originY) return;
    st->originX = left;
    st->originY = top;
    fillArea(st, area);
}

static const int NEIGH_R[4] = { -1, 1, 0, 0 };
static const int NEIGH_C[4] = { 0, 0, -1, 1 };

static int inArea(int r, int c)
{
    return r >= 0 && r < AREA_MAX && c >= 0 && c < AREA_MAX;
}

/* Depth-first reachability with an explicit stack of flat cell indices. */
int dfsReachable(char area[][AREA_MAX], Point from, Point to)
{
    static unsigned char seen[AREA_MAX][AREA_MAX];
    int stack[MAX_PATH_CELLS];
    int top = 0, goal;

    if (!inArea(from.row, from.col) || !inArea(to.row, to.col)) return 0;
    memset(seen, 0, sizeof seen);
    goal = to.row * AREA_MAX + to.col;
    stack[top++] = from.row * AREA_MAX + from.col;
    seen[from.row][from.col] = 1;

    while (top > 0) {
        int cur = stack[--top];
        int r = cur / AREA_MAX, c = cur % AREA_MAX, d;
        if (cur == goal) return 1;
        for (d = 0; d < 4; d++) {
            int nr = r + NEIGH_R[d], nc = c + NEIGH_C[d];
            if (!inArea(nr, nc) || area[nr][nc] == '#' || seen[nr][nc]) continue;
            seen[nr][nc] = 1;
            stack[top++] = nr * AREA_MAX + nc;
        }
    }
    return 0;
}

/* Breadth-first search shared by both public path queries. With a goal cell it
   finds the shortest route to it; with goal == NULL it stops at the nearest
   treasure ('T'). The path is written start-to-end and its length returned,
   or -1 when nothing is reachable. */
static int searchPath(char area[][AREA_MAX], Point from, const Point *goal, Point path[])
{
    static int prev[AREA_MAX][AREA_MAX];     /* -1 unseen, -2 root, else parent index */
    int queue[MAX_PATH_CELLS];
    int head = 0, tail = 0;

    if (!inArea(from.row, from.col)) return -1;
    if (goal && !inArea(goal->row, goal->col)) return -1;

    memset(prev, 0xFF, sizeof prev);
    prev[from.row][from.col] = -2;
    queue[tail++] = from.row * AREA_MAX + from.col;

    while (head < tail) {
        int cur = queue[head++];
        int r = cur / AREA_MAX, c = cur % AREA_MAX, d;
        int hit = goal ? (r == goal->row && c == goal->col) : (area[r][c] == 'T');

        if (hit) {
            int len = 0, i, walk = cur;
            while (walk != -2) {
                path[len].row = walk / AREA_MAX;
                path[len].col = walk % AREA_MAX;
                len++;
                walk = prev[walk / AREA_MAX][walk % AREA_MAX];
            }
            for (i = 0; i < len / 2; i++) {
                Point t = path[i];
                path[i] = path[len - 1 - i];
                path[len - 1 - i] = t;
            }
            return len;
        }
        for (d = 0; d < 4; d++) {
            int nr = r + NEIGH_R[d], nc = c + NEIGH_C[d];
            if (!inArea(nr, nc) || area[nr][nc] == '#' || prev[nr][nc] != -1) continue;
            prev[nr][nc] = cur;
            queue[tail++] = nr * AREA_MAX + nc;
        }
    }
    return -1;
}

int bfsShortestPath(char area[][AREA_MAX], Point from, Point to, Point path[])
{
    return searchPath(area, from, &to, path);
}

static int nearestTreasurePath(char area[][AREA_MAX], Point from, Point path[])
{
    return searchPath(area, from, NULL, path);
}

/* Plain-text status row for piped runs: same fields as the boxed panel. */
static void logStatusLine(const DungeonState *st, const Player *p, int steps)
{
    char bar[32];
    int width = 20, i;
    int filled = p->maxHp > 0 ? p->hp * width / p->maxHp : 0;

    if (filled < 0) filled = 0;
    if (filled > width) filled = width;
    for (i = 0; i < width; i++) bar[i] = i < filled ? '#' : '-';
    bar[width] = '\0';
    ui_log("Posisi dunia (%d,%d) | langkah %d | HP %d/%d [%s] | gold %d | seed %u",
           st->posX, st->posY, steps, p->hp, p->maxHp, bar, p->gold, st->seed);
}

/* Records a pickup as used and turns its cell into floor in the cached window. */
static void markLooted(DungeonState *st, int x, int y, char area[][AREA_MAX])
{
    if (st->takenCount < MAX_TAKEN_CELLS) {
        st->taken[st->takenCount].row = y;
        st->taken[st->takenCount].col = x;
        st->takenCount++;
    }
    area[y - st->originY][x - st->originX] = '.';
}

/* ======================================================================
 *  Chest loot and the reel animation
 * ==================================================================== */

typedef struct {
    int kind;          /* 0 gold, 1 potion, 2 equipment */
    int amount;
    Item item;
    int rarity;
} ChestLoot;

/* Equipment uses the same rarity weights as the gacha; potion and gold
   fill the rest of the table. Everything is a function of (seed, x, y). */
static void drawChestLoot(unsigned int seed, int x, int y, ChestLoot *out)
{
    int roll = (int)(cellHash(seed ^ 0x5bf03635u, x, y) % 100u);

    memset(out, 0, sizeof *out);
    if (roll < CHEST_EQUIPMENT_PCT) {
        int tier = (int)(cellHash(seed ^ 0x2545f491u, x, y) % 100u) + 1;

        out->kind = 2;
        out->rarity = tier >= 98 ? RARITY_LEGENDARY
                    : tier >= 86 ? RARITY_EPIC
                    : tier >= 61 ? RARITY_RARE
                    : 1;
    } else if (roll < CHEST_EQUIPMENT_PCT + CHEST_POTION_PCT) {
        out->kind = 1;
        out->amount = CHEST_POTION_COUNT;
    } else {
        out->kind = 0;
        out->amount = CHEST_GOLD_MIN
            + (int)(cellHash(seed, x, y) % (unsigned int)(CHEST_GOLD_MAX - CHEST_GOLD_MIN + 1));
    }
}

/* Reel geometry: the longest label ("Legendary") is 9 wide, so every label is
   padded to nine inside a ten-column cell, leaving one gap between names. */
#define REEL_CELL 10
#define REEL_LABEL 9
#define REEL_VIEW 40
#define REEL_SCROLL_FRAMES 30    /* decelerating travel */
#define REEL_SETTLE_FRAMES 6     /* blink after landing */
#define REEL_FRAMES (REEL_SCROLL_FRAMES + REEL_SETTLE_FRAMES)

static int reelRarity(int index, int salt)
{
    return (int)(cellHash((unsigned int)salt * 2654435761u, index, 7) % 4u) + 1;
}

/* Hands over the rolled loot and writes the frame's message. Equipment goes
   through gacha's pullOnce so duplicate and full-bag rules live in one place. */
static void grantLoot(Player *p, const ChestLoot *loot, const Item catalog[],
                      int catalogCount, char *message)
{
    if (loot->kind == 1) {
        p->potion += loot->amount;
        if (p->potion > MAX_POTION) p->potion = MAX_POTION;
        msgf(message, "Chest: +%d potion.", loot->amount);
        return;
    }
    if (loot->kind == 0) {
        p->gold += loot->amount;
        msgf(message, "Chest: +%d gold.", loot->amount);
        return;
    }
    {
        int before = p->itemCount;
        int price = duplicatePrice(loot->rarity);

        if (!pullOnce(p, catalog, catalogCount, loot->rarity)) {
            p->gold += price;
            msgf(message, "Inventory penuh, %s dijual jadi +%d gold.",
                    rarityName(loot->rarity), price);
        } else if (p->itemCount > before) {
            const Item *got = &p->inventory[before];
            msgf(message, "Chest: [%s] %s (power %d)!",
                    rarityName(got->rarity), got->name, got->power);
        } else {
            msgf(message, "Chest: %s (duplikat) jadi +%d gold.",
                    rarityName(loot->rarity), price);
        }
    }
}

/* Applies whatever the player stepped on (full-screen battle path) and writes
   the frame message. */
static void resolveTile(Player *p, const Monster monsters[], int monsterCount,
                        const Item catalog[], int catalogCount,
                        char tile, int wx, int wy, char *message)
{
    switch (tile) {
    case 'T':
        p->gold += TREASURE_GOLD;
        msgf(message, "Treasure! +%d gold.", TREASURE_GOLD);
        break;
    case 'G': {
        unsigned int span = (unsigned int)(DUNGEON_GOLD_MAX - DUNGEON_GOLD_MIN + 1);
        int amount = DUNGEON_GOLD_MIN
                     + (int)(cellHash(p->seed ^ 0x27d4eb2fu, wx, wy) % span);
        p->gold += amount;
        msgf(message, "Gold! +%d gold.", amount);
        break;
    }
    case 'M':
        if (monsterCount > 0) {
            const Monster *m = &monsters[cellHash(p->seed ^ 0x1b873593u, wx, wy)
                                         % (unsigned int)monsterCount];
            msgf(message, "Monster %s muncul!", m->name);
            startBattleAgainst(p, m);
        }
        break;
    case 'C': {
        ChestLoot loot;
        drawChestLoot(p->seed, wx, wy, &loot);
        grantLoot(p, &loot, catalog, catalogCount, message);
        break;
    }
    default:
        break;
    }
}

/* ======================================================================
 *  Viewport, camera, fog
 * ==================================================================== */

/* Fog of war. Distance is measured in "square" screen units (a character cell
   is about twice as tall as wide), and sorted into bands: 0 fully lit,
   1..3 fading, FOG_BANDS hidden. */
#define FOG_REACH 7.0f
#define FOG_ASPECT 2.0f
#define FOG_BANDS 4

static int fogBand(int dr, int dc)
{
    float u = (float)dc;
    float v = (float)dr * FOG_ASPECT;
    float d2 = u * u + v * v;
    float limit = FOG_REACH * FOG_REACH * FOG_ASPECT;
    float t;

    if (d2 > limit) return FOG_BANDS;
    t = d2 / limit;
    if (t <= 0.12f) return 0;
    if (t <= 0.36f) return 1;
    if (t <= 0.64f) return 2;
    return 3;
}

#define CAMERA_MARGIN 3
#define PANEL_ROWS 7
#define STATUS_ROWS 5
#define STATUS_ROWS_NARROW 6
#define STATUS_LABEL_W 8

typedef struct { int x, y; } ViewCam;

static int statusRows(int wid)
{
    return wid < 50 ? STATUS_ROWS_NARROW : STATUS_ROWS;
}

/* The viewport is the interior of the map box: whatever remains after the
   frame, status panel, message row and (during an encounter) the side panel. */
static void computeViewport(int panelActive, int *w, int *h)
{
    int cols = caps_interactive() ? caps_cols() : UI_COLS;
    int rows = caps_interactive() ? caps_rows() : UI_ROWS;
    int panel = panelActive ? PANEL_ROWS : 0;

    *w = cols - 2;
    if (*w > AREA_MAX - 2) *w = AREA_MAX - 2;
    if (*w < 11) *w = 11;
    *h = rows - (7 + statusRows(*w) + panel);
    if (*h > VIEW_HEIGHT) *h = VIEW_HEIGHT;
    if (*h < 5) *h = 5;
}

/* Scrolls only when the player gets within `margin` of the border. The world
   is endless, so the camera is never clamped. */
static void followCamera(ViewCam *cam, int px, int py, int vw, int vh, int margin)
{
    int mx = vw > 2 * margin + 1 ? margin : 0;
    int my = vh > 2 * margin + 1 ? margin : 0;

    if (px - cam->x < mx) cam->x = px - mx;
    if (px - cam->x > vw - 1 - mx) cam->x = px - (vw - 1 - mx);
    if (py - cam->y < my) cam->y = py - my;
    if (py - cam->y > vh - 1 - my) cam->y = py - (vh - 1 - my);
}

/* ======================================================================
 *  Map painting
 * ==================================================================== */

/* Wall colour region: each 24x24 block of the world picks one palette. */
#define REGION_SPAN 24

static int regionIndex(unsigned int seed, int x, int y)
{
    return (int)(cellHash(seed ^ 0x3C6EF372u, flooredDivide(x, REGION_SPAN),
                          flooredDivide(y, REGION_SPAN)) % BIOME_COUNT);
}

static const char *playerGlyph(void)
{
    return caps_interactive() ? "&" : "@";
}

static const char *trailGlyph(void)
{
    return caps_interactive() ? "~" : "+";
}

/* Lit style per tile type. */
static Style tileStyle(char tile)
{
    switch (tile) {
    case 'T':
    case 'G': return ST_GOLD;
    case 'C': return ST_ACCENT;
    case 'M': return ST_DANGER;
    default:  return ST_DIM;
    }
}

static char tileLetter(char tile)
{
    return tile == 'T' ? '$' : tile;
}

/* One map cell: footprints first, then terrain, hidden past the fog edge.
   Fogged walls switch to the hollow block so outlines survive in the dark. */
static void paintTile(unsigned int seed, char area[][AREA_MAX], char trail[][AREA_MAX],
                      int r, int c, int wx, int wy, int band, int srow, int scol)
{
    char tile = area[r][c];
    int region;
    Style dimmed;

    if (band >= FOG_BANDS) {
        render_text(srow, scol, ST_DIM, " ");
        return;
    }
    dimmed = band > 0 ? ST_FOG_LEVEL(band - 1) : ST_TEXT;

    if (trail[r][c] == '*') {
        render_text(srow, scol, band > 0 ? dimmed : ST_SUCCESS, "%s", trailGlyph());
        return;
    }
    region = regionIndex(seed, wx, wy);
    if (tile == '#') {
        if (band > 0)
            render_text(srow, scol, ST_BIOME_FOG(band - 1, region),
                        "%s", caps_glyphs()->blockEmpty);
        else
            render_text(srow, scol, ST_BIOME(region), "%s", caps_glyphs()->blockFull);
        return;
    }
    render_text(srow, scol, band > 0 ? dimmed : tileStyle(tile), "%c", tileLetter(tile));
}

static void paintMap(char area[][AREA_MAX], const DungeonState *st, const ViewCam *cam,
                     char trail[][AREA_MAX], int vw, int vh, int wid)
{
    int sy, sx;

    ui_panel(2, 0, wid, vh + 2, "Map");
    for (sy = 0; sy < vh; sy++) {
        int wy = cam->y + sy;
        for (sx = 0; sx < vw; sx++) {
            int wx = cam->x + sx;
            int ar = wy - st->originY, ac = wx - st->originX;
            int srow = 3 + sy, scol = 1 + sx;

            if (wx == st->posX && wy == st->posY)
                render_text(srow, scol, ST_TITLE, "%s", playerGlyph());
            else if (!inArea(ar, ac))
                render_text(srow, scol, ST_DIM, " ");
            else
                paintTile(st->seed, area, trail, ar, ac, wx, wy,
                          fogBand(wy - st->posY, wx - st->posX), srow, scol);
        }
    }
}

/* ======================================================================
 *  Encounter panel (battle without leaving the map)
 * ==================================================================== */

typedef struct {
    int active;
    Monster enemy;
    int enemyHp;
    char log[3][80];       /* newest last */
    int logCount;
} Skirmish;

typedef struct {
    int active;
    ChestLoot loot;
    int frame;
} ReelState;

static void msgf(char *dst, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(dst, MSG_LEN, fmt, ap);
    va_end(ap);
}

static void fightLog(Skirmish *f, const char *fmt, ...)
{
    va_list ap;

    if (f->logCount == 3) {
        memmove(f->log[0], f->log[1], sizeof f->log[0]);
        memmove(f->log[1], f->log[2], sizeof f->log[1]);
        f->logCount = 2;
    }
    va_start(ap, fmt);
    vsnprintf(f->log[f->logCount], sizeof f->log[0], fmt, ap);
    va_end(ap);
    f->logCount++;
}

/* The monster is picked from the seed exactly like the full-screen battle,
   so a given cell always holds the same one. */
static int startFight(Skirmish *f, const Player *p, const Monster monsters[],
                      int monsterCount, int wx, int wy)
{
    const Monster *m;

    if (monsterCount <= 0) return 0;
    m = &monsters[cellHash(p->seed ^ 0x1b873593u, wx, wy) % (unsigned int)monsterCount];
    memset(f, 0, sizeof *f);
    f->enemy = *m;
    f->enemyHp = m->hp;
    f->active = 1;
    fightLog(f, "%s menghadang!", m->name);
    return 1;
}

/* Damage with the same crit rule as battle.c, kept local on purpose. */
static int strikeDamage(int atk, int def, int *crit)
{
    int dmg = calculateDamage(atk, def);

    *crit = (int)(plat_rand() % 100) < CRIT_CHANCE;
    return *crit ? dmg * CRIT_MULTIPLIER : dmg;
}

static void enemyStrikes(Skirmish *f, Player *p)
{
    int crit;
    int dmg = strikeDamage(f->enemy.atk, totalDef(p), &crit);

    p->hp -= dmg;
    fightLog(f, "%s menyerang, damage %d%s", f->enemy.name, dmg, crit ? " KRITIS!" : "");
}

static void fightAttack(Skirmish *f, Player *p, char *message)
{
    int crit;
    int dmg = strikeDamage(totalAtk(p), f->enemy.def, &crit);

    f->enemyHp -= dmg;
    fightLog(f, "Kamu menyerang, damage %d%s", dmg, crit ? " KRITIS!" : "");
    if (f->enemyHp > 0) {
        enemyStrikes(f, p);
        return;
    }
    f->enemyHp = 0;
    fightLog(f, "%s kalah!", f->enemy.name);
    addExp(p, f->enemy.exp);
    p->gold += f->enemy.gold;
    p->score += f->enemy.exp;
    f->active = 0;
    msgf(message, "%s kalah. +%d EXP, +%d gold, +%d skor.",
         f->enemy.name, f->enemy.exp, f->enemy.gold, f->enemy.exp);
}

static void fightDefend(Skirmish *f, Player *p, char *message)
{
    int crit;
    int raw = strikeDamage(f->enemy.atk, totalDef(p), &crit);
    int dmg = raw / 2;

    if (dmg < 1) dmg = 1;
    p->hp -= dmg;
    fightLog(f, "Bertahan: damage masuk %d (dari %d)", dmg, raw);
    msgf(message, "Bertahan, damage masuk %d.", dmg);
}

static void fightHeal(Skirmish *f, Player *p, char *message)
{
    if (p->potion <= 0) {
        fightLog(f, "Potion habis!");
        msgf(message, "Potion habis, giliran tidak terpakai.");
        return;
    }
    p->potion--;
    p->hp += POTION_HEAL;
    if (p->hp > p->maxHp) p->hp = p->maxHp;
    fightLog(f, "Potion: HP %d/%d", p->hp, p->maxHp);
    msgf(message, "Potion dipakai, HP %d/%d.", p->hp, p->maxHp);
    enemyStrikes(f, p);
}

static void fightFlee(Skirmish *f, Player *p, char *message)
{
    if (plat_rand() % 2 == 0) {
        f->active = 0;
        fightLog(f, "Kabur berhasil.");
        msgf(message, "Kabur berhasil, tanpa hadiah.");
        return;
    }
    fightLog(f, "Kabur gagal!");
    msgf(message, "Kabur gagal!");
    enemyStrikes(f, p);
}

/* ======================================================================
 *  Side panels and status
 * ==================================================================== */

/* HP bar width shared by the status and encounter panels. */
static int hpBarWidth(int wid, int valueCol, int numLen)
{
    int w = wid - valueCol - numLen - 4;
    if (w > 30) w = 30;
    if (w < 10) w = 10;
    return w;
}

static void paintFight(const Skirmish *f, int row, int wid)
{
    char num[24];
    int nameLen = ui_visible_len(f->enemy.name);
    int nameMax = wid / 2 - 2;
    int valueCol, numLen, barW, i;

    if (nameMax < 4) nameMax = 4;
    if (nameLen > nameMax) nameLen = nameMax;
    valueCol = 2 + nameLen + 2;
    snprintf(num, sizeof num, "%d/%d", f->enemyHp, f->enemy.hp);
    numLen = ui_visible_len(num);
    barW = hpBarWidth(wid, valueCol, numLen);

    ui_panel(row, 0, wid, PANEL_ROWS, "Duel");
    render_text_clipped(row + 1, 2, nameLen, ST_DANGER, "%s", f->enemy.name);
    ui_hp_bar_n(row + 1, valueCol, barW, f->enemyHp, f->enemy.hp);
    render_text(row + 1, valueCol + barW + 2, style_hp(f->enemyHp, f->enemy.hp), "%s", num);
    for (i = 0; i < 3; i++) {
        int idx = f->logCount - 3 + i;
        if (idx >= 0)
            render_text_clipped(row + 2 + i, 2, wid - 4, ST_TEXT, "%s", f->log[idx]);
    }
    render_text_clipped(row + 5, 2, wid - 4, ST_DIM,
                        "A: serang  |  D: bertahan  |  P: potion  |  R: kabur");
}

/* Chest reel: a strip of rarity names slides past a window and decelerates
   onto the result (squared easing), then the winner blinks and the prize is
   spelled out. The outcome is fixed beforehand; the animation is cosmetic. */
static void paintReel(const ReelState *rl, int row, int wid)
{
    static const char *names[] = { "Common", "Rare", "Epic", "Legendary" };
    static const char *dots[] = { "", ".", "..", "..." };
    int view = REEL_VIEW;
    int settled = rl->frame >= REEL_SCROLL_FRAMES;
    int blink = settled && ((rl->frame - REEL_SCROLL_FRAMES) % 2 == 1);
    int win, x0, offset, i;

    while (view > REEL_CELL && view > wid - 4) view -= REEL_CELL;
    win = (view / REEL_CELL / 2) * REEL_CELL;
    x0 = 1 + (wid - 2 - view) / 2;
    if (x0 < 1) x0 = 1;
    if (settled) {
        offset = win;
    } else {
        int left = REEL_SCROLL_FRAMES - rl->frame;
        offset = win + (left * left) / 8;
    }

    ui_panel(row, 0, wid, PANEL_ROWS, "Peti");
    if (x0 > 2) {
        render_text(row + 1, x0 - 2, ST_BORDER, "%s", caps_glyphs()->blockEmpty);
        render_text(row + 1, x0 + view, ST_BORDER, "%s", caps_glyphs()->blockEmpty);
    }
    for (i = 0; i <= view / REEL_CELL; i++) {
        int x = i * REEL_CELL - offset % REEL_CELL;
        int index = i + offset / REEL_CELL;
        int isWinner = settled && x == win;
        int rarity = isWinner ? (rl->loot.rarity > 0 ? rl->loot.rarity : 1)
                              : reelRarity(index, 0);
        Style look = isWinner ? (blink ? ST_SELECTED : ST_TITLE) : ST_DIM;

        if (x < 0 || x + REEL_LABEL > view) continue;
        render_text(row + 1, x0 + x, look, "%-*s", REEL_LABEL, names[rarity - 1]);
    }
    render_text(row + 2, x0 + win + REEL_LABEL / 2, ST_ACCENT, "%s", settled ? "^" : "");

    if (!settled) {
        render_text_clipped(row + 3, 2, wid - 4, ST_DIM, "Mengocok hadiah%s",
                            dots[(rl->frame / 2) % 4]);
        return;
    }
    {
        int rarity = rl->loot.rarity > 0 ? rl->loot.rarity : 1;
        render_text(row + 3, 2, ST_BORDER, "%s", caps_glyphs()->marker);
        if (rl->loot.kind == 2)
            render_text_clipped(row + 3, 4, wid - 6, style_rarity(rarity),
                                "Equipment %s", names[rarity - 1]);
        else if (rl->loot.kind == 1)
            render_text_clipped(row + 3, 4, wid - 6, ST_SUCCESS, "Potion +%d", rl->loot.amount);
        else
            render_text_clipped(row + 3, 4, wid - 6, ST_GOLD, "Gold +%d", rl->loot.amount);
        render_text_clipped(row + 4, 2, wid - 4, ST_DIM, "Hadiah masuk otomatis.");
    }
}

/* Status box: HP bar, position / steps / gold, seed. Labels sit in a fixed
   column so values line up; narrow boxes move steps and gold to their own row. */
static void paintStatus(const DungeonState *st, const Player *p, int steps,
                        int row, int wid)
{
    char hpText[24], where[32], stepText[48];
    int valueCol = 2 + STATUS_LABEL_W;
    int narrow = wid < 50;
    int seedRow = row + (narrow ? 4 : 3);
    int hpLen, barW, x;

    ui_panel(row, 0, wid, narrow ? STATUS_ROWS_NARROW : STATUS_ROWS,
             p->name[0] ? p->name : "Petualang");

    snprintf(hpText, sizeof hpText, "%d/%d", p->hp, p->maxHp);
    hpLen = ui_visible_len(hpText);
    barW = hpBarWidth(wid, valueCol, hpLen);
    render_text(row + 1, 2, ST_DIM, "HP");
    ui_hp_bar_n(row + 1, valueCol, barW, p->hp, p->maxHp);
    render_text(row + 1, valueCol + barW + 2, style_hp(p->hp, p->maxHp), "%s", hpText);

    snprintf(where, sizeof where, "(%d, %d)", st->posX, st->posY);
    snprintf(stepText, sizeof stepText, "Langkah %d", steps);
    render_text(row + 2, 2, ST_DIM, "Lokasi");
    render_text(row + 2, valueCol, ST_TEXT, "%s", where);
    x = valueCol + ui_visible_len(where) + 3;
    if (narrow) {
        render_text(row + 3, valueCol, ST_TEXT, "%s", stepText);
        x = valueCol + ui_visible_len(stepText) + 3;
        render_text_clipped(row + 3, x, wid - x - 2, ST_GOLD, "Gold %d", p->gold);
    } else {
        render_text_clipped(row + 2, x, wid - x - 2, ST_TEXT, "%s", stepText);
        x += ui_visible_len(stepText) + 3;
        render_text_clipped(row + 2, x, wid - x - 2, ST_GOLD, "Gold %d", p->gold);
    }
    render_text(seedRow, 2, ST_DIM, "Seed");
    render_text(seedRow, valueCol, ST_DIM, "%u", st->seed);
}

/* ======================================================================
 *  Session state and the frame painter
 * ==================================================================== */

typedef struct {
    Player *p;
    DungeonState *st;
    char (*area)[AREA_MAX];
    char (*trail)[AREA_MAX];
    Point *path;
    const Item *catalog;
    int catalogCount;
    const Monster *monsters;
    int monsterCount;
    int steps, hintsUsed;
    int finished;
    int keepFrame;          /* skip the next repaint (a full-screen battle just drew) */
    ViewCam cam;
    Skirmish fight;
    ReelState reel;
    char msg[MSG_LEN];
} Session;

static void paintScene(Session *s)
{
    const DungeonState *st = s->st;
    int panelUp = s->fight.active || s->reel.active;
    int vw, vh, wid, statusRow;

    computeViewport(panelUp, &vw, &vh);
    wid = caps_interactive() ? vw + 2 : UI_COLS;

    if (!caps_interactive()) {
        int ax = st->posX - st->originX, ay = st->posY - st->originY;
        int ty, tx;

        ui_frame("Dungeon");
        for (ty = 0; ty < vh; ty++) {
            for (tx = 0; tx < vw; tx++) {
                int dr = ty - vh / 2, dc = tx - vw / 2;
                int ar = ay + dr, ac = ax + dc;
                int srow = 2 + ty, scol = 1 + tx;

                if (ty == vh / 2 && tx == vw / 2)
                    render_text(srow, scol, ST_TITLE, "%s", playerGlyph());
                else if (!inArea(ar, ac))
                    render_text(srow, scol, ST_DIM, " ");
                else
                    paintTile(st->seed, s->area, s->trail, ar, ac,
                              st->posX + dc, st->posY + dr, fogBand(dr, dc), srow, scol);
            }
        }
        ui_flush();
        logStatusLine(st, s->p, s->steps);
        ui_log("%s", s->msg);
        ui_line_begin("Gerak (W/A/S/D, H hint %d gold, Q keluar): ", HINT_COST);
        return;
    }

    followCamera(&s->cam, st->posX, st->posY, vw, vh, CAMERA_MARGIN);
    recenterArea(s->st, s->area, s->cam.x, s->cam.y, vw, vh);

    ui_frame("Dungeon");
    paintMap(s->area, st, &s->cam, s->trail, vw, vh, wid);
    statusRow = 2 + vh + 2 + (panelUp ? PANEL_ROWS : 0);
    if (s->fight.active) paintFight(&s->fight, 2 + vh + 2, wid);
    else if (s->reel.active) paintReel(&s->reel, 2 + vh + 2, wid);
    paintStatus(st, s->p, s->steps, statusRow, wid);
    render_text_clipped(statusRow + statusRows(wid), 2, wid - 4, ST_DIM, "%s", s->msg);
    if (statusRow + statusRows(wid) + 2 < caps_rows()) {
        char tips[96];
        snprintf(tips, sizeof tips,
                 "W/A/S/D atau panah: jalan  |  H: hint (%d gold)  |  Q: keluar  |  $ = treasure",
                 HINT_COST);
        ui_footer_line(tips);
    }
    ui_flush();
}

/* ======================================================================
 *  Seed entry
 * ==================================================================== */

unsigned int randomWorldSeed(void)
{
    return (unsigned int)time(NULL);
}

/* Strict decimal parse into 32 bits; trailing blanks are tolerated. */
static int parseSeedText(const char *text, unsigned int *out)
{
    char *end;
    unsigned long v;

    errno = 0;
    v = strtoul(text, &end, 10);
    while (*end != '\0' && isspace((unsigned char)*end)) end++;
    if (text[0] == '-' || *end != '\0' || errno == ERANGE || v > 4294967295UL) return 0;
    *out = (unsigned int)v;
    return 1;
}

/* Returns 1 with *out set, or 0 when the player backs out (Esc, TUI only).
   An empty entry means "roll one for me". */
int promptWorldSeedTry(unsigned int *out)
{
    char line[32];
    unsigned int seed;

    if (!caps_interactive()) {
        for (;;) {
            int got;
            ui_line_begin("Seed dunia (Enter saja untuk acak): ");
            got = ui_line_read(line, sizeof line);
            ui_line_end();
            if (got <= 0 || line[0] == '\0') {
                *out = randomWorldSeed();
                ui_line_note("Seed acak dipilih: %u", *out);
                return 1;
            }
            if (parseSeedText(line, out)) return 1;
            ui_line_error("Seed harus angka bulat 0 sampai 4294967295.");
        }
    }

    ui_input_screen("Game Baru");
    for (;;) {
        int got;
        ui_line_begin("Seed dunia (Enter saja untuk acak):");
        got = readLineEsc(line, sizeof line);
        if (got < 0) {
            ui_line_end();
            return 0;
        }
        if (got == 0 || line[0] == '\0') {
            seed = randomWorldSeed();
            ui_line_note("Seed acak dipilih: %u", seed);
            ui_line_end();
            *out = seed;
            return 1;
        }
        if (parseSeedText(line, &seed)) {
            ui_line_end();
            *out = seed;
            return 1;
        }
        ui_line_error("Seed harus angka bulat 0 sampai 4294967295.");
    }
}

unsigned int promptWorldSeed(void)
{
    unsigned int seed = 0;
    if (!promptWorldSeedTry(&seed)) seed = randomWorldSeed();
    return seed;
}

/* ======================================================================
 *  Command handlers
 * ==================================================================== */

static void centreCameraOnPlayer(Session *s)
{
    int vw, vh;
    computeViewport(0, &vw, &vh);
    s->cam.x = s->st->posX - vw / 2;
    s->cam.y = s->st->posY - vh / 2;
}

/* One frame of the chest reel; the prize is applied when the strip lands. */
static void advanceReel(Session *s)
{
    ReelState *rl = &s->reel;

    rl->frame++;
    if (rl->frame >= REEL_FRAMES) {
        grantLoot(s->p, &rl->loot, s->catalog, s->catalogCount, s->msg);
        rl->active = 0;
        autosave_publish(s->p, AS_SCREEN_DUNGEON, NULL, 0, s->st, s->steps, s->hintsUsed, 0);
        return;
    }
    platform_sleep_ms(rl->frame <= REEL_SCROLL_FRAMES ? 46 + rl->frame * 3 : 130);
}

/* Reads one command. Returns 1 with *cmd set, 0 to leave the loop (EOF),
   or -1 when the input produced nothing to act on and the frame should repaint. */
static int readCommand(Session *s, char *cmd)
{
    if (caps_interactive()) {
        char ch;
        TermKey k = term_getkey(&ch);

        switch (k) {
        case KEY_EOF:    return 0;
        case KEY_UP:     *cmd = 'W'; return 1;
        case KEY_DOWN:   *cmd = 'S'; return 1;
        case KEY_LEFT:   *cmd = 'A'; return 1;
        case KEY_RIGHT:  *cmd = 'D'; return 1;
        case KEY_ESC:    *cmd = 'Q'; return 1;
        case KEY_CHAR:   *cmd = (char)toupper((unsigned char)ch); return 1;
        default:         return -1;      /* resize, enter, anything else */
        }
    } else {
        char buf[256];
        if (ui_line_read(buf, sizeof buf) <= 0) return 0;
        if (buf[0] == '\0' || buf[1] != '\0') {
            msgf(s->msg, "Masukkan satu huruf: W/A/S/D, H, atau Q.");
            return -1;
        }
        *cmd = (char)toupper((unsigned char)buf[0]);
        return 1;
    }
}

/* While an encounter is up, only its action keys are accepted. */
static void handleFightKey(Session *s, char cmd)
{
    Player *p = s->p;
    Skirmish *f = &s->fight;

    switch (cmd) {
    case 'A': fightAttack(f, p, s->msg); break;
    case 'D': fightDefend(f, p, s->msg); break;
    case 'P': fightHeal(f, p, s->msg); break;
    case 'R':
    case 'Q': fightFlee(f, p, s->msg); break;
    default:
        msgf(s->msg, "Battle: A serang, D bertahan, P potion, R kabur.");
        return;
    }
    if (p->hp > 0) {
        if (!f->active)
            autosave_publish(p, AS_SCREEN_DUNGEON, NULL, 0, s->st, s->steps, s->hintsUsed, 1);
        return;
    }

    p->hp = 0;
    f->active = 0;
    if (battleGameOverScreen(p) == 1) {
        resetPlayer(p);
        msgf(s->msg, "Run direset. Level, gold, dan item kembali ke awal.");
        centreCameraOnPlayer(s);
    } else {
        autosave_publish(p, AS_SCREEN_MENU, NULL, 0, NULL, 0, 0, 1);
        msgf(s->msg, "Run berakhir. Kembali ke menu utama.");
        s->finished = 1;
    }
}

static void walk(Session *s, int dRow, int dCol)
{
    DungeonState *st = s->st;
    Player *p = s->p;
    int wx = st->posX + dCol, wy = st->posY + dRow;
    char tile = dungeonCell(st->seed, wx, wy);
    int rewarded = 0;

    if (tile == '#') {
        msgf(s->msg, "Tembok! Tidak bisa lewat.");
        return;
    }
    st->posX = wx;
    st->posY = wy;
    s->steps++;
    memset(s->trail, ' ', (size_t)AREA_MAX * AREA_MAX);

    if (!isPickup(tile) || wasLooted(st, wx, wy)) {
        msgf(s->msg, "Posisi (%d,%d), langkah %d.", wx, wy, s->steps);
        autosave_publish(p, AS_SCREEN_DUNGEON, NULL, 0, st, s->steps, s->hintsUsed, 0);
        return;
    }

    markLooted(st, wx, wy, s->area);
    rewarded = tile != 'M';
    if (tile == 'C' && caps_interactive()) {
        /* the reel shares the encounter panel slot; loot lands when it stops */
        drawChestLoot(p->seed, wx, wy, &s->reel.loot);
        s->reel.frame = 0;
        s->reel.active = 1;
        msgf(s->msg, "Chest terbuka, mengocok hadiah...");
    } else if (tile == 'M' && caps_interactive()
               && startFight(&s->fight, p, s->monsters, s->monsterCount, wx, wy)) {
        msgf(s->msg, "Monster %s muncul! A serang, D bertahan, P potion, R kabur.",
             s->fight.enemy.name);
    } else {
        resolveTile(p, s->monsters, s->monsterCount, s->catalog, s->catalogCount,
                    tile, wx, wy, s->msg);
        if (tile == 'M') {
            if (battleRunEnded()) {
                /* game over inside the full-screen battle: leave the dungeon */
                battleClearRunEnded();
                autosave_publish(p, battleRunAborted() ? AS_SCREEN_MENU : AS_SCREEN_HUB,
                                 NULL, 0, NULL, 0, 0, 1);
                msgf(s->msg, battleRunAborted() ? "Run berakhir. Kembali ke menu utama."
                                                : "Kamu kalah. Run direset dari awal.");
                s->finished = 1;
                return;
            }
            s->keepFrame = 1;        /* the battle screen already drew its frame */
        }
    }
    autosave_publish(p, AS_SCREEN_DUNGEON, NULL, 0, st, s->steps, s->hintsUsed, rewarded);
}

static void useHint(Session *s)
{
    Player *p = s->p;
    DungeonState *st = s->st;
    Point here;
    int len, i;

    if (s->hintsUsed >= MAX_HINTS) {
        msgf(s->msg, "Hint sudah habis (maks %d kali).", MAX_HINTS);
        return;
    }
    if (p->gold < HINT_COST) {
        msgf(s->msg, "Gold kurang, hint butuh %d gold.", HINT_COST);
        return;
    }
    p->gold -= HINT_COST;
    s->hintsUsed++;
    memset(s->trail, ' ', (size_t)AREA_MAX * AREA_MAX);
    here.row = st->posY - st->originY;
    here.col = st->posX - st->originX;
    len = nearestTreasurePath(s->area, here, s->path);
    if (len < 0) {
        msgf(s->msg, "Di sekitar sini tidak ada treasure.");
    } else {
        for (i = 0; i < len; i++) s->trail[s->path[i].row][s->path[i].col] = '*';
        msgf(s->msg, "Treasure terdekat %d langkah dari sini. Sisa hint %d.",
             len - 1, MAX_HINTS - s->hintsUsed);
    }
    autosave_publish(p, AS_SCREEN_DUNGEON, NULL, 0, st, s->steps, s->hintsUsed, 1);
}

static void leaveDungeon(Session *s)
{
    if (caps_interactive()
        && !confirmPrompt("Keluar dungeon? Progress langkah hilang. (y/n): ")) {
        msgf(s->msg, "Keluar dungeon dibatalkan.");
        return;
    }
    if (!caps_interactive()) term_cursor(1);
    /* the summary rides on the hub's message row, so no extra keypress is needed */
    set_message("Keluar dungeon. Langkah total: %d.", s->steps);
    autosave_publish(s->p, AS_SCREEN_HUB, NULL, 0, NULL, 0, 0, 1);
    s->finished = 1;
}

static void playLoop(Session *s)
{
    centreCameraOnPlayer(s);
    while (!s->finished) {
        char cmd = 0;
        int got;

        if (s->keepFrame) s->keepFrame = 0;
        else paintScene(s);
        if (platform_shutdown_requested()) break;

        if (s->reel.active) {
            advanceReel(s);          /* no input is read until the reel lands */
            continue;
        }
        got = readCommand(s, &cmd);
        if (got == 0) break;
        if (got < 0) continue;

        if (s->fight.active) {
            handleFightKey(s, cmd);
            continue;
        }
        switch (cmd) {
        case 'W': walk(s, -1, 0); break;
        case 'S': walk(s, 1, 0);  break;
        case 'A': walk(s, 0, -1); break;
        case 'D': walk(s, 0, 1);  break;
        case 'H': useHint(s);     break;
        case 'Q': leaveDungeon(s); break;
        default:  msgf(s->msg, "Gerakan tidak dikenal."); break;
        }
    }
    if (!s->finished && !caps_interactive()) term_cursor(1);
}

/* ======================================================================
 *  Entry points
 * ==================================================================== */

static void openSession(Session *s, Player *p, DungeonState *st,
                        char area[][AREA_MAX], char trail[][AREA_MAX], Point path[],
                        int steps, int hints, const char *firstMessage,
                        const Item catalog[], int catalogCount,
                        const Monster monsters[], int monsterCount)
{
    memset(s, 0, sizeof *s);
    s->p = p;
    s->st = st;
    s->area = area;
    s->trail = trail;
    s->path = path;
    s->catalog = catalog;
    s->catalogCount = catalogCount;
    s->monsters = monsters;
    s->monsterCount = monsterCount;
    s->steps = steps;
    s->hintsUsed = hints;
    msgf(s->msg, "%s", firstMessage);
}

/* Bottom-right-most open cell of the window: the "far end" for the opening
   connectivity check, so it never lands inside a wall. */
static int farthestOpenCell(char area[][AREA_MAX], Point *out)
{
    int r, c;
    for (r = AREA_MAX - 3; r >= 0; r--)
        for (c = AREA_MAX - 3; c >= 0; c--)
            if (area[r][c] != '#') {
                out->row = r;
                out->col = c;
                return 1;
            }
    return 0;
}

void runDungeon(Player *p, const Item catalog[], int catalogCount,
                const Monster monsters[], int monsterCount)
{
    char area[AREA_MAX][AREA_MAX];
    char trail[AREA_MAX][AREA_MAX];
    Point path[MAX_PATH_CELLS];
    DungeonState st;
    Session session;
    Point start, goal;
    const char *opening;

    st.seed = p->seed;
    st.posX = 1;
    st.posY = 1;
    st.takenCount = 0;
    st.originX = (flooredDivide(st.posX, CHUNK_SIZE) - CACHED_CHUNKS / 2) * CHUNK_SIZE;
    st.originY = (flooredDivide(st.posY, CHUNK_SIZE) - CACHED_CHUNKS / 2) * CHUNK_SIZE;
    fillArea(&st, area);
    memset(trail, ' ', sizeof trail);

    /* The full-screen TUI goes straight to the map (seed and goal are visible
       in its panels). Piped runs keep the intro because their transcripts are
       matched line by line. */
    if (!caps_interactive()) {
        char entry[16];
        ui_log("Dunia dungeon dibangun dari seed %u. Masukkan seed ini lagi kapan saja untuk peta yang persis sama.", st.seed);
        ui_log("Jalan ke segala arah. Kumpulkan treasure ($), lalu tekan Q kalau sudah puas.");
        ui_line_begin("Tekan Enter untuk masuk: ");
        /* 1 = empty Enter, 0 = EOF: a piped blank line enters the dungeon */
        if (ui_line_read(entry, sizeof entry) <= 0) {
            ui_line_end();
            return;
        }
        ui_line_end();
        term_cursor(0);
    }

    /* sanity check: the spawn must reach the far corner of the first window */
    start.row = st.posY - st.originY;
    start.col = st.posX - st.originX;
    opening = (farthestOpenCell(area, &goal) && dfsReachable(area, start, goal))
                  ? "Area awal tersambung dari titik awal sampai isi terjauh (DFS)."
                  : "Area awal tidak tersambung.";

    openSession(&session, p, &st, area, trail, path, 0, 0, opening,
                catalog, catalogCount, monsters, monsterCount);
    playLoop(&session);
}

/* Continues a run restored from autosave, at the saved position. */
void resumeDungeon(Player *p, const DungeonState *saved, int steps, int hints,
                   const Item catalog[], int catalogCount,
                   const Monster monsters[], int monsterCount)
{
    char area[AREA_MAX][AREA_MAX];
    char trail[AREA_MAX][AREA_MAX];
    Point path[MAX_PATH_CELLS];
    DungeonState st = *saved;
    Session session;

    fillArea(&st, area);
    memset(trail, ' ', sizeof trail);
    openSession(&session, p, &st, area, trail, path, steps, hints,
                "Sesi dipulihkan dari autosave.",
                catalog, catalogCount, monsters, monsterCount);
    playLoop(&session);
}
