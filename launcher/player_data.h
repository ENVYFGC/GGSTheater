#pragma once
#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>
#include "ggst_api.h"

namespace player {

struct Game {
    api::Replay r;
    api::Side me, opp;
    bool win = false;
    long long change = 0;
    bool hasChange = false;
};

struct Set {
    std::vector<size_t> games;
    std::string oppId, oppName, date;
    int oppChara = -1, wins = 0, losses = 0;
    long long change = 0;
    bool hasChange = false;
};

struct CharaInfo {
    int chara = -1, rank = 0, level = 0, streakMax = 0, loadedGames = 0;
    long long dr = 0, rp = 0;
};

struct Matchup {
    int chara = -1, wins = 0, losses = 0;
};

inline bool Ranked(const Game& g) { return g.r.mode == 7 && g.me.score != 0; }

inline long long RatingValue(long long score) { return score >= 10000000 ? score - 10000000 : score; }

inline std::string RatingText(long long score)
{
    if (score == 0) return "-";
    return score >= 10000000 ? std::to_string(score - 10000000) + " DR" : std::to_string(score) + " RP";
}

inline std::vector<Game> BuildGames(const std::vector<api::Replay>& rows, const std::string& playerId)
{
    std::vector<Game> out;
    for (const api::Replay& r : rows) {
        Game g;
        g.r = r;
        const bool p1 = r.p1.id == playerId;
        if (!p1 && r.p2.id != playerId) continue;
        g.me = p1 ? r.p1 : r.p2;
        g.opp = p1 ? r.p2 : r.p1;
        g.win = (r.result == 1) == p1;
        out.push_back(g);
    }
    std::stable_sort(out.begin(), out.end(), [](const Game& a, const Game& b) { return a.r.date > b.r.date; });
    for (size_t i = 0; i < out.size(); ++i) {
        if (!Ranked(out[i])) continue;
        for (size_t k = i; k-- > 0;) {
            if (out[k].me.chara != out[i].me.chara || !Ranked(out[k])) continue;
            if ((out[k].me.score >= 10000000) == (out[i].me.score >= 10000000)) {
                out[i].change = out[k].me.score - out[i].me.score;
                out[i].hasChange = true;
            }
            break;
        }
    }
    return out;
}

inline std::vector<Set> BuildSets(const std::vector<Game>& games, int chara)
{
    std::vector<Set> sets;
    for (size_t i = 0; i < games.size(); ++i) {
        const Game& g = games[i];
        if (chara >= 0 && g.me.chara != chara) continue;
        if (sets.empty() || sets.back().oppId != g.opp.id || sets.back().oppChara != g.opp.chara ||
            games[sets.back().games.back()].me.chara != g.me.chara || games[sets.back().games.back()].r.mode != g.r.mode) {
            Set s;
            s.oppId = g.opp.id;
            s.oppName = g.opp.name;
            s.oppChara = g.opp.chara;
            s.date = g.r.date;
            sets.push_back(s);
        }
        Set& s = sets.back();
        s.games.push_back(i);
        (g.win ? s.wins : s.losses) += 1;
        if (g.hasChange) { s.change += g.change; s.hasChange = true; }
    }
    return sets;
}

inline std::vector<Matchup> BuildMatchups(const std::vector<Game>& games, int chara)
{
    std::map<int, Matchup> m;
    for (const Game& g : games) {
        if (chara >= 0 && g.me.chara != chara) continue;
        Matchup& x = m[g.opp.chara];
        x.chara = g.opp.chara;
        (g.win ? x.wins : x.losses) += 1;
    }
    std::vector<Matchup> out;
    for (auto& [k, v] : m) out.push_back(v);
    std::sort(out.begin(), out.end(), [](const Matchup& a, const Matchup& b) { return a.wins + a.losses > b.wins + b.losses; });
    return out;
}

inline std::vector<CharaInfo> BuildCharas(const std::string& profile, const std::vector<Game>& games)
{
    std::vector<CharaInfo> out;
    for (int c = 0; c < api::kCharaCount; ++c) {
        const std::string p = api::CharaCode(c);
        CharaInfo ci;
        ci.chara = c;
        if (!profile.empty() && !p.empty()) {
            ci.rank = static_cast<int>(api::JsonInt(profile, p + "_RankMatchRating"));
            ci.dr = api::JsonInt(profile, p + "_MasterRatingPt");
            ci.rp = api::JsonInt(profile, p + "_RankMatchRatingPt");
            ci.level = static_cast<int>(api::JsonInt(profile, p + "_Lv"));
            ci.streakMax = static_cast<int>(api::JsonInt(profile, p + "_RankMatchWinChainMax"));
        }
        for (const Game& g : games) if (g.me.chara == c) ++ci.loadedGames;
        if (ci.rank > 0 || ci.loadedGames > 0) out.push_back(ci);
    }
    std::sort(out.begin(), out.end(), [](const CharaInfo& a, const CharaInfo& b) {
        if (a.rank != b.rank) return a.rank > b.rank;
        if (a.dr != b.dr) return a.dr > b.dr;
        if (a.rp != b.rp) return a.rp > b.rp;
        return a.loadedGames > b.loadedGames;
    });
    return out;
}

inline std::vector<std::string> OtherNames(const std::vector<Game>& games, const std::string& current)
{
    std::vector<std::string> out;
    std::set<std::string> seen{current};
    for (const Game& g : games)
        if (seen.insert(g.me.name).second) out.push_back(g.me.name);
    return out;
}

}
