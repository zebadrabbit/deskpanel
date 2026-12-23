#include "wow.h"

#include <stdio.h>
#include <string.h>

#include "json_util.h"

static long long big_or_none(const cJSON *o, const char *k)
{
    const cJSON *v = js_get(o, k);
    return cJSON_IsNumber(v) ? (long long)v->valuedouble : WOW_NONE;
}

bool wow_parse(const char *json, size_t len, wow_t *out)
{
    memset(out, 0, sizeof *out);
    cJSON *root = cJSON_ParseWithLength(json, len);
    const cJSON *w = js_get(root, "wow");
    if (!cJSON_IsObject(w)) {
        cJSON_Delete(root);
        return false;
    }
    out->age_ms = js_big(root, "age_ms");
    out->level = js_num(w, "level");
    out->bag_free = js_num(w, "bag_free");
    out->bag_total = js_num(w, "bag_total");
    out->durability = (int)big_or_none(w, "durability");
    out->xp = js_big(w, "xp");
    out->xp_max = js_big(w, "xp_max");
    out->rested = js_big(w, "rested");
    out->money = js_big(w, "money");
    out->combat = js_yes(w, "combat");
    out->dead = js_yes(w, "dead");
    out->resting = js_yes(w, "resting");
    out->mounted = js_yes(w, "mounted");
    out->sticky = js_yes(w, "sticky");
    out->flying = js_yes(w, "flying");
    out->mail = js_yes(w, "mail");
    out->dps = js_num(w, "dps");
    out->ammo = (int)big_or_none(w, "ammo");
    out->damage = js_big(w, "damage");
    for (const cJSON *f = js_first(w, "fights"); f && out->nfights < WOW_FIGHTS; f = f->next) {
        out->fights[out->nfights++] = cJSON_IsNumber(f) ? (int)f->valuedouble : 0;
    }
    const cJSON *st = js_get(w, "stats");
    static const char *const names[5] = {"strength", "agility", "stamina", "intellect", "spirit"};
    for (int i = 0; i < 5; i++) {
        out->stats[i] = js_num(st, names[i]);
    }
    out->attack_power = js_num(st, "attack_power");
    out->armor = js_num(st, "armor");
    const cJSON *crit = js_get(st, "crit");
    out->crit = cJSON_IsNumber(crit) ? (float)crit->valuedouble : 0;
    js_str(out->zone, sizeof out->zone, w, "zone");
    js_str(out->subzone, sizeof out->subzone, w, "subzone");
    const cJSON *s = js_get(w, "session");
    out->seconds = js_num(s, "seconds");
    out->paused = js_yes(s, "paused");
    out->gold = js_big(s, "gold");
    out->has_rate = cJSON_IsNumber(js_get(s, "gold_per_hour"));
    out->gold_per_hour = big_or_none(s, "gold_per_hour");
    out->bag_value = js_big(w, "bag_value");
    out->loot_value = js_big(w, "loot_value");
    out->loot_per_hour = big_or_none(w, "loot_value_per_hour");
    out->prices_as_of = js_big(w, "prices_as_of");
    out->more_items = js_num(w, "more_items");
    for (const cJSON *i = js_first(w, "items"); i && out->nitems < WOW_ITEMS; i = i->next) {
        wow_item_t *it = &out->items[out->nitems++];
        js_str(it->name, sizeof it->name, i, "name");
        it->bag = js_num(i, "bag");
        it->looted = js_num(i, "looted");
        const cJSON *r = js_get(i, "per_hour");
        it->per_hour = cJSON_IsNumber(r) ? (float)r->valuedouble : WOW_NONE;
        it->price = big_or_none(i, "price");
        it->value = big_or_none(i, "value");
    }
    for (const cJSON *i = js_first(w, "professions"); i && out->nprofs < WOW_PROFS; i = i->next) {
        wow_prof_t *p = &out->profs[out->nprofs++];
        js_str(p->name, sizeof p->name, i, "name");
        p->rank = js_num(i, "rank");
        p->max = js_num(i, "max");
        p->bonus = js_num(i, "bonus");
        p->gained = js_num(i, "gained");
    }
    cJSON_Delete(root);
    return true;
}

void wow_coins(char *buf, size_t n, long long copper)
{
    const char *sign = copper < 0 ? "-" : "";
    long long c = copper < 0 ? -copper : copper;
    if (c >= 10000) {
        snprintf(buf, n, "%s%lldg %02llds", sign, c / 10000, c / 100 % 100);
    } else if (c >= 100) {
        snprintf(buf, n, "%s%llds %02lldc", sign, c / 100, c % 100);
    } else {
        snprintf(buf, n, "%s%lldc", sign, c);
    }
}
