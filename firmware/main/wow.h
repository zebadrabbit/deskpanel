// The WoW page's document: GET /api/v1/wow, {"age_ms": N, "wow": {...}} as the bridge (wow/bridge) posted it.
// Plain C: the simulator uses it too.
#pragma once

#include <stdbool.h>
#include <stddef.h>

#define WOW_ITEMS 10 // the bridge sends its ten most valuable piles
#define WOW_FIGHTS 60 // the bridge keeps a session's last sixty fights
#define WOW_PROFS 6   // the strip carries six professions at most
#define WOW_NONE  -1 // a figure the bridge couldn't give (no price, a rate too early in the session)

typedef struct {
    char name[28];
    int bag, looted;       // in the bags now; looted this session
    float per_hour;        // looted per hour, or WOW_NONE
    long long price, value; // copper each and for the pile, or WOW_NONE
} wow_item_t;

typedef struct {
    char name[20];
    int rank, max, bonus; // the level, its cap before more training, and what a lure or a racial adds
    int gained;           // points gained this session
} wow_prof_t;

typedef struct {
    long long age_ms; // how old the bridge's last post was when the aggregator answered
    int level, bag_free, bag_total;
    int durability;   // percent of the most worn item, or WOW_NONE
    long long xp, xp_max, rested, money;
    bool combat, dead, resting, mounted, flying;
    bool sticky; // /dpl auto: keep the panel on this page
    bool mail; // unread mail is waiting (the minimap envelope)
    int dps;          // this fight's damage per second (the last fight's once it's over), 0 = none yet
    long long damage; // ... and its total
    int nfights, fights[WOW_FIGHTS]; // each fight's damage per second this session, oldest first
    int stats[5];     // strength, agility, stamina, intellect, spirit
    int attack_power, armor;
    float crit;       // percent
    int ammo;         // in the ammunition slot, or WOW_NONE
    char zone[25], subzone[25];
    int seconds;      // the session's clock
    bool paused;
    long long gold, gold_per_hour;       // earned this session (may be negative); per hour or WOW_NONE (has_rate false)
    long long bag_value, loot_value, loot_per_hour; // loot_per_hour as gold_per_hour
    bool has_rate;
    long long prices_as_of; // unix seconds, 0 = no prices
    int nitems, more_items;
    wow_item_t items[WOW_ITEMS];
    int nprofs;
    wow_prof_t profs[WOW_PROFS]; // in the game's order: the two main ones, then the secondary ones
} wow_t;

bool wow_parse(const char *json, size_t len, wow_t *out);
// "12g 34s", "34s 56c" or "56c": two units at most, so it fits a narrow column. A minus sign for a loss.
void wow_coins(char *buf, size_t n, long long copper);
