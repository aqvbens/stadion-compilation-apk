// Battle cheats (cheats.h, GitHub issue #203, as Plethron has them): the game side. Compiled with the game code, since
// it reads the battle structs, but kept in the port, so game/ holds only decomp code. The battle calls these hooks
// (StadionPort.h); each returns the game's own behaviour unless a cheat is on (Port_CheatPlayers).
//
// A cheat is set per player (controller port). The player of an active Pokémon is the trainer who brought it
// (ActivePokemon.teamRoster), and only a human trainer (isHuman without bit 1): the COM never gets a player's cheats.
//
// Everything here changes the running battle only: the active Pokémon's battle state (state.runtime) and, for HP and
// status, its entry in the battle's roster copy (teamRoster->pokemonPicked), which the HUD follows. Neither is the
// N64 save or a Game Boy cartridge.
#include <stdio.h>

#include "global.h"
#include "game_state.h"
#include "status.h"
#include "gb_data.h"
#include "fragments/battle_engine/battle_engine.h"

#include "StadionPort.h"
#include "cheats.h"

void ApplyParalysisSpeedCut(ActivePokemon* arg0);
void ApplyBurnAttackCut(ActivePokemon* arg0);
s32 PortEnh_BattleIsDemo(void);

// one line on stderr each time a cheat changes what happens (test runs check them; a battle prints a handful)
#define CHEAT_LOG(...) fprintf(stderr, "[cheats] " __VA_ARGS__)

static s32 Cheat_Side(ActivePokemon* ap) {
    return ap == sActivePokemon[1];
}

static TeamRoster* Cheat_Owner(ActivePokemon* ap) {
    if (ap == NULL) {
        return NULL;
    }
    return ap->teamRoster;
}

// A player's trainer: not the COM (isHuman 2 or 3), and not in the attract mode's demo battle or its scripted scenes.
static s32 Cheat_IsPlayer(TeamRoster* trainer) {
    return trainer != NULL && !(trainer->isHuman & 2) && !PortEnh_BattleIsDemo();
}

// the cheat is on for the trainer who brought this active Pokémon
static s32 Cheat_OnFor(s32 cheat, ActivePokemon* ap) {
    s32 players = Port_CheatPlayers(cheat);
    TeamRoster* owner;

    if (players == 0) {
        return 0;
    }
    owner = Cheat_Owner(ap);
    return Cheat_IsPlayer(owner) && ((players >> (owner->controllerPort & 3)) & 1);
}

// the cheat is on for any player on this side (the opponent's effects: who they battle may be either tag partner)
static s32 Cheat_OnForSide(s32 cheat, ActivePokemon* ap) {
    s32 players = Port_CheatPlayers(cheat);
    s32 i;

    if (players == 0 || ap == NULL || ap->sessionTeams == NULL) {
        return 0;
    }
    for (i = 0; i < 2 && i < ap->sessionTeams->tagTeamSize; i++) {
        TeamRoster* trainer = ap->sessionTeams->tagTeamMember[i];
        if (Cheat_IsPlayer(trainer) && ((players >> (trainer->controllerPort & 3)) & 1)) {
            return 1;
        }
    }
    return Cheat_OnFor(cheat, ap);
}

// the active Pokémon whose battle state this is; NULL for the COM AI's scratch copies, which are left alone
static ActivePokemon* Cheat_Active(BattleMonRuntime* rt) {
    s32 i;

    for (i = 0; i < 2; i++) {
        if (rt != NULL && sActivePokemon[i] != NULL && &sActivePokemon[i]->state.runtime == rt) {
            return sActivePokemon[i];
        }
    }
    return NULL;
}

static ActivePokemon* Cheat_Foe(ActivePokemon* ap) {
    if (sActivePokemon[0] == ap) {
        return sActivePokemon[1];
    }
    if (sActivePokemon[1] == ap) {
        return sActivePokemon[0];
    }
    return NULL;
}

static BattleMon* Cheat_RosterMon(ActivePokemon* ap) {
    TeamRoster* owner = Cheat_Owner(ap);
    s32 slot = ap->state.rosterIndex;

    if (owner == NULL || slot < 0 || slot >= 6) {
        return NULL;
    }
    return &owner->pokemonPicked[slot];
}

void PortCheat_BattleFrame(void) {
    s32 i;

    for (i = 0; i < 2; i++) {
        ActivePokemon* ap = sActivePokemon[i];
        BattleMonRuntime* rt;
        BattleMon* mon;

        if (ap == NULL || ap->teamRoster == NULL) {
            continue;
        }
        rt = &ap->state.runtime;
        mon = Cheat_RosterMon(ap);
        // (a Pokémon at 0 HP is fainting: it is not brought back, so Self-Destruct and Explosion still end it; recoil
        // and poison that the battle stages and then copies into displayHp are topped up again the frame after)
        if (Cheat_OnFor(PORT_CHEAT_INFINITE_HP, ap) && rt->displayHp != 0 && rt->displayHp < rt->maxHp) {
            CHEAT_LOG("Infinite HP: side %d HP %d -> %d\n", i, rt->displayHp, rt->maxHp);
            rt->displayHp = rt->maxHp;
            if (mon != NULL && mon->hp != 0) {
                mon->hp = mon->maxHp;
            }
        }
        if (Cheat_OnFor(PORT_CHEAT_NO_STATUS, ap) &&
            (rt->pendingStatusCondition != 0 || (rt->immobilizedReason & IMMOBILIZED_CONFUSED) ||
             (rt->uniqueStatusFlags & UNIQUE_STATUS_TOXIC))) {
            CHEAT_LOG("Status always good: side %d status %02X confused %d cured\n", i, rt->pendingStatusCondition,
                      (rt->immobilizedReason & IMMOBILIZED_CONFUSED) != 0);
            if (rt->pendingStatusCondition & 0x40) {
                // paralysis quartered the battle Speed (ApplyParalysisSpeedCut): give it back
                rt->modifiedSpeed = rt->modifiedSpeed * 4 > 999 ? 999 : rt->modifiedSpeed * 4;
            }
            if (rt->pendingStatusCondition & 0x10) {
                // burn halved the battle Attack (ApplyBurnAttackCut)
                rt->modifiedAttack = rt->modifiedAttack * 2 > 999 ? 999 : rt->modifiedAttack * 2;
            }
            rt->pendingStatusCondition = 0;
            rt->immobilizedReason &= ~IMMOBILIZED_CONFUSED;
            rt->confusionTurnsLeft = 0;
            rt->uniqueStatusFlags &= ~UNIQUE_STATUS_TOXIC;
            rt->toxicCounter = 0;
            if (mon != NULL) {
                mon->statusCondition = 0;
            }
        }
    }
}

int32_t PortCheat_ShieldDamage(BattleMonRuntime* target) {
    ActivePokemon* ap = Cheat_Active(target);

    if (!Cheat_OnFor(PORT_CHEAT_INFINITE_HP, ap)) {
        return 0;
    }
    CHEAT_LOG("Infinite HP: side %d took no damage (HP %d/%d)\n", Cheat_Side(ap), target->displayHp, target->maxHp);
    return 1;
}

int32_t PortCheat_KeepPp(int32_t side) {
    if (side < 0 || side >= 2 || !Cheat_OnFor(PORT_CHEAT_INFINITE_PP, sActivePokemon[side])) {
        return 0;
    }
    CHEAT_LOG("Infinite PP: side %d spent no PP\n", side);
    return 1;
}

int32_t PortCheat_ForceMiss(BattleMonRuntime* user, BattleMonRuntime* target) {
    ActivePokemon* t = Cheat_Active(target);

    // only a move aimed at the other side (not a Pokémon's own, which have no target here)
    if (t == NULL || Cheat_Active(user) != Cheat_Foe(t) || !Cheat_OnFor(PORT_CHEAT_FOE_NEVER_HITS, t)) {
        return 0;
    }
    CHEAT_LOG("Opponent never hits: side %d's move missed\n", !Cheat_Side(t));
    return 1;
}

int32_t PortCheat_SureHit(BattleMonRuntime* user) {
    ActivePokemon* ap = Cheat_Active(user);

    if (!Cheat_OnFor(PORT_CHEAT_NEVER_MISS, ap)) {
        return 0;
    }
    CHEAT_LOG("Your moves never miss: side %d skipped the accuracy roll\n", Cheat_Side(ap));
    return 1;
}

int32_t PortCheat_MoveOrder(int32_t first_side) {
    s32 first0 = Cheat_OnFor(PORT_CHEAT_MOVE_FIRST, sActivePokemon[0]);
    s32 first1 = Cheat_OnFor(PORT_CHEAT_MOVE_FIRST, sActivePokemon[1]);
    s32 side = first_side;

    if (first0 && !first1) {
        side = 0;
    } else if (first1 && !first0) {
        side = 1;
    }
    if (first0 || first1) {
        CHEAT_LOG("Always your turn first: side %d acts first (the game picked %d)\n", side, first_side);
    }
    return side;
}

// Gen 1 stat formula (pokered CalcStat, ComputePokemonStat): ((base + DV) * 2 + ceil(sqrt(stat exp)) / 4) * level / 100
// + 5, the square root capped at 255. Perfect: DV 15, stat exp 65535 (255 / 4 = 63); minimum: DV 0, stat exp 0.
static u16 Cheat_Stat(u32 base, s32 perfect, u32 level) {
    u32 v = ((base + (perfect ? 15 : 0)) * 2 + (perfect ? 63 : 0)) * level / 100 + 5;

    return v > 999 ? 999 : (u16)v;
}

void PortCheat_InitRuntime(ActivePokemon* ap) {
    BattleMonRuntime* rt;
    SpeciesData* base;
    s32 perfect;
    s32 minimum;

    if (ap == NULL) {
        return;
    }
    rt = &ap->state.runtime;
    if (rt->id < 1 || rt->id > 151) {
        return;
    }
    perfect = Cheat_OnFor(PORT_CHEAT_PERFECT_STATS, ap);
    minimum = Cheat_OnForSide(PORT_CHEAT_FOE_MIN_STATS, Cheat_Foe(ap)) && Cheat_Owner(ap) != NULL;
    if (perfect == minimum) { // neither, or both (a player ticked both against each other: leave the game's stats)
        return;
    }
    base = &gSpeciesData[rt->id - 1];
    // rt->unk_26 is the level (damage calculation)
    rt->unmodifiedAttack = rt->modifiedAttack = Cheat_Stat(base->baseAttack, perfect, rt->unk_26);
    rt->unmodifiedDefense = rt->modifiedDefense = Cheat_Stat(base->baseDefense, perfect, rt->unk_26);
    rt->unmodifiedSpeed = rt->modifiedSpeed = Cheat_Stat(base->baseSpeed, perfect, rt->unk_26);
    rt->unmodifiedSpecial = rt->modifiedSpecial = Cheat_Stat(base->baseSpecial, perfect, rt->unk_26);
    ApplyParalysisSpeedCut(ap);
    ApplyBurnAttackCut(ap);
    CHEAT_LOG("%s: mode %d side %d species %d L%d Atk %d Def %d Spd %d Spc %d\n",
              perfect ? "Perfect stats" : "Opponent minimum stats", gSessionContext.mode, Cheat_Side(ap), rt->id,
              rt->unk_26, rt->unmodifiedAttack, rt->unmodifiedDefense, rt->unmodifiedSpeed, rt->unmodifiedSpecial);
}
