// Wizard's Vault objective counting. The daily "Log In" objective (id 133) is
// reported complete by the API before the account has logged in that day, so
// it must only count once claimed (issue #12). Other objectives count when
// claimed or when their progress is full.
#include "core/Gw2ApiClient.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QTextStream>

static int g_pass = 0, g_fail = 0;
static QTextStream out(stdout);

static void check(bool ok, const QString &what)
{
    if (ok) { ++g_pass; out << "  ok    " << what << "\n"; }
    else    { ++g_fail; out << "  FAIL  " << what << "\n"; }
}

static QJsonObject objective(int id, int current, int complete, bool claimed)
{
    return QJsonObject{
        {"id", id}, {"title", "x"}, {"track", "PvE"}, {"acclaim", 10},
        {"progress_current", current}, {"progress_complete", complete},
        {"claimed", claimed}};
}

static Gw2ApiClient::VaultStatus parse(const QJsonArray &objectives)
{
    return Gw2ApiClient::parseVault(QJsonObject{
        {"meta_progress_current", 0}, {"meta_progress_complete", 4},
        {"meta_reward_claimed", false}, {"objectives", objectives}});
}

int main()
{
    out << "vault\n";

    // Start of day: login reported full but not claimed, nothing else done.
    auto fresh = parse({objective(133, 1, 1, false), objective(10, 0, 5, false),
                        objective(20, 0, 3, false)});
    check(fresh.objectivesComplete == 0, "unclaimed Log In does not count");
    check(fresh.objectivesTotal == 3, "Log In still counts toward the total");

    auto claimed = parse({objective(133, 1, 1, true), objective(10, 0, 5, false)});
    check(claimed.objectivesComplete == 1, "claimed Log In counts");

    auto others = parse({objective(133, 1, 1, false), objective(10, 5, 5, false),
                         objective(20, 1, 3, true), objective(30, 1, 3, false)});
    check(others.objectivesComplete == 2,
          "other objectives count when full or claimed, not when partial");

    out << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail ? 1 : 0;
}
