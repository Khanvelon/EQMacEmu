#include "../client.h"
#include "../worldserver.h"
#include "../zone.h"
#include "../data_bucket.h"
#include "../guild_mgr.h"
#include "../../common/guilds.h"
#include "../../common/servertalk.h"
#include "../../common/strings.h"
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <map>
#include <string>

extern WorldServer worldserver;

// Guild PVP windows for Plane of Time instances (the "reverse invasion").
//   #pvpinstance start [confirm]   guild leader: open a 24 hour window while the guild's Phase 1 is available
//   #pvpinstance list              show open windows and the state each is in
//   #pvpinstance join <guild>      consent to enter that guild's instance while it welcomes invaders
//
// A window moves through states, all derived from data buckets that expire on their own (see Zone::GuildPVPStateFor):
//   Challenge  the first hour. Other guilds may invade. Invaders win by completing any Phase 1 trial with enough of them
//              alive in its lane (decided by the Plane of Time controller script, which calls eq.guild_pvp_claim()).
//   Held       the host kept its thread of time: invaders are barred, double loot rolls for the rest of the window.
//   Claimed    the invaders won: the instance opens to anyone, the invaders present are marked and may be fought by anyone,
//              and the host cannot start a new attempt for a while (guild_pvp_penalty).
//
// Other buckets:
//   guild_pvp_instance_cd:<guild_id>     optional cooldown, see Quarm:GuildPVPInstanceCooldownHours
//   pvp_instance_target:<character_id>   guild a player has chosen to enter, see Client::GetPVPInstanceTarget()
//   pvp_instance_marked:<character_id>   marked invader of a claimed instance, see Client::IsPVPMarkedInvader()

namespace {
constexpr int PVP_INSTANCE_SECONDS = 24 * 60 * 60;

void PVPInstanceUsage(Client *c)
{
	c->Message(Chat::White, "#pvpinstance start - (guild leader) open a 24 hour PVP window for your guild's Plane of Time instances while your Phase 1 is available. It asks for confirmation and cannot be ended early.");
	c->Message(Chat::White, "#pvpinstance list - show open windows and their state");
	c->Message(Chat::White, "#pvpinstance join <guild name> - choose a guild's instance to enter while it welcomes invaders. Enter Plane of Time as usual; you will arrive in that guild's instance.");
}

std::string PVPInstanceTimeLeft(uint32 seconds)
{
	return fmt::format("{}h {}m", seconds / 3600, (seconds % 3600) / 60);
}

// The Plane of Time controller (NPC 223077 in potimeb) keeps each guild's timeline in quest globals:
//   time_guild_<id>   owner guild          time_kills_<id>    boss kills, one group of 0/1 digits per phase
//   time_timers_<id>  12 deadlines (seconds / 100)             time_cycle_<id>   "<started>;<ends>;<checkpoint 0/1>"
// Phase 1 is "available" when the guild would run its Phase 1 trials if it started an attempt now. This mirrors
// FindGuildInstance and CheckPhaseStatus(1) in quests/potimeb/223077.lua.
constexpr uint32 PVP_TIME_CONTROLLER_NPC = 223077;
constexpr uint32 PVP_TIME_CONTROLLER_ZONE = 223;

// BEGIN PURE: no game or database types below this line until END PURE (compiled by a standalone test)
bool PVPTimeCycle(const std::string &value, unsigned long long &ends, int &checkpoint)
{
	unsigned long long started = 0;
	char flag = 0;
	if (sscanf(value.c_str(), "%llu;%llu;%c", &started, &ends, &flag) != 3 || (flag != '0' && flag != '1'))
		return false;
	if (started == 0 || ends - started != 6ULL * 86400ULL + 18ULL * 3600ULL)
		return false;
	checkpoint = flag == '1' ? 1 : 0;
	return true;
}

bool PVPTimeAnyTimerActive(const std::string &timers, unsigned long long now)
{
	size_t pos = 0;
	while (pos <= timers.size()) {
		size_t end = timers.find(';', pos);
		if (end == std::string::npos) end = timers.size();
		if (end > pos && strtoull(timers.substr(pos, end - pos).c_str(), nullptr, 10) * 100ULL >= now) return true;
		pos = end + 1;
	}
	return false;
}

bool PVPTimePhaseOneAvailable(const std::map<std::string, std::string> &globals, unsigned long long guild_id, unsigned long long now)
{
	unsigned long long timeline = 0;
	for (const auto &entry : globals) {
		if (entry.first.compare(0, 11, "time_guild_") != 0) continue;
		const unsigned long long id = strtoull(entry.first.c_str() + 11, nullptr, 10);
		if (id == 0 || strtoull(entry.second.c_str(), nullptr, 10) != guild_id) continue;

		const std::string n = std::to_string(id);
		const bool has_cycle = globals.count("time_cycle_" + n) > 0;
		if (!((globals.count("time_kills_" + n) && globals.count("time_timers_" + n)) || has_cycle)) continue;

		bool retired = false;
		unsigned long long ends = 0;
		int checkpoint = 0;
		if (has_cycle) {
			if (PVPTimeCycle(globals.at("time_cycle_" + n), ends, checkpoint)) retired = now >= ends;
		} else {
			const auto expires = globals.find("time_expires_" + n);
			const auto timers = globals.find("time_timers_" + n);
			const unsigned long long deadline = expires == globals.end() ? 0 : strtoull(expires->second.c_str(), nullptr, 10);
			retired = deadline > 0 && now >= deadline && !(timers != globals.end() && PVPTimeAnyTimerActive(timers->second, now));
		}
		if (retired) continue;
		if (timeline == 0 || id < timeline) timeline = id;
	}
	if (timeline == 0) return true;   // no live timeline: a new one starts at Phase 1

	const std::string n = std::to_string(timeline);
	unsigned long long ends = 0;
	int checkpoint = 0;
	const auto cycle = globals.find("time_cycle_" + n);
	if (cycle != globals.end() && PVPTimeCycle(cycle->second, ends, checkpoint) && checkpoint == 1)
		return false;   // phases 1 to 3 are skipped for the rest of the cycle

	const auto kills = globals.find("time_kills_" + n);
	if (kills == globals.end()) return true;
	const std::string group = kills->second.substr(0, kills->second.find(';'));
	if (group.empty() || group.find('0') != std::string::npos) return true;   // a Phase 1 boss is alive

	const auto timers = globals.find("time_timers_" + n);
	if (timers == globals.end()) return true;
	const std::string first = timers->second.substr(0, timers->second.find(';'));
	return now >= strtoull(first.c_str(), nullptr, 10) * 100ULL;   // killed bosses return once the Phase 1 timer passes
}
// END PURE

bool GuildPhaseOneAvailable(uint32 guild_id)
{
	const std::string live = "(`expdate` = 0 OR `expdate` IS NULL OR `expdate` > UNIX_TIMESTAMP())";
	auto ids = database.QueryDatabase(fmt::format(
		"SELECT SUBSTRING(`name`, 12) FROM `quest_globals` WHERE `charid` = 0 AND `npcid` = {} AND `zoneid` = {} "
		"AND `name` LIKE 'time_guild_%' AND `value` = '{}' AND {}",
		PVP_TIME_CONTROLLER_NPC, PVP_TIME_CONTROLLER_ZONE, guild_id, live
	));
	if (!ids.Success()) {
		return false;   // cannot tell: do not open a window
	}

	std::string names;
	for (auto row : ids) {
		const std::string id = row[0] ? row[0] : "";
		if (id.empty() || id.find_first_not_of("0123456789") != std::string::npos) continue;
		for (const char *prefix : {"time_guild_", "time_kills_", "time_timers_", "time_cycle_", "time_expires_"}) {
			names += (names.empty() ? "'" : ",'") + std::string(prefix) + id + "'";
		}
	}
	if (names.empty()) {
		return true;   // no timeline yet: a new one starts at Phase 1
	}

	auto rows = database.QueryDatabase(fmt::format(
		"SELECT `name`, `value` FROM `quest_globals` WHERE `charid` = 0 AND `npcid` = {} AND `zoneid` = {} "
		"AND `name` IN ({}) AND {}",
		PVP_TIME_CONTROLLER_NPC, PVP_TIME_CONTROLLER_ZONE, names, live
	));
	if (!rows.Success()) {
		return false;
	}
	std::map<std::string, std::string> globals;
	for (auto row : rows) {
		if (row[0] && row[1]) globals[row[0]] = row[1];
	}
	return PVPTimePhaseOneAvailable(globals, guild_id, static_cast<unsigned long long>(time(nullptr)));
}

const char *PVPStateLabel(GuildPVPState state)
{
	switch (state) {
		case GuildPVPState::Challenge: return "challenge - invaders welcome";
		case GuildPVPState::Held: return "held by the host - closed to invaders";
		case GuildPVPState::Claimed: return "claimed by invaders - open to anyone";
		default: return "closed";
	}
}
}

void command_pvpinstance(Client *c, const Seperator *sep)
{
	if (!RuleB(Quarm, EnableGuildPVPInstance)) {
		c->Message(Chat::Red, "Guild PVP instances are not enabled on this server.");
		return;
	}

	const std::string sub = Strings::ToLower(sep->arg[1]);

	if (sub == "start") {
		const uint32 guild_id = c->GuildID();
		if (guild_id <= 1 || guild_id == GUILD_NONE || c->GuildRank() != GUILD_LEADER) {
			c->Message(Chat::Red, "Only a guild leader can open a guild PVP window.");
			return;
		}
		if (!guild_mgr.IsGuildRaidEnabled(guild_id)) {
			c->Message(Chat::Red, "Your guild does not have guild instances enabled.");
			return;
		}

		const auto key = fmt::format("guild_pvp_instance:{}", guild_id);
		if (!DataBucket::GetData(key).empty()) {
			c->Message(Chat::Red, "%s", fmt::format(
				"Your guild's PVP window is already open ({} left).",
				PVPInstanceTimeLeft(Strings::ToUnsignedInt(DataBucket::GetDataRemaining(key)))
			).c_str());
			return;
		}

		const auto cooldown_key = fmt::format("guild_pvp_instance_cd:{}", guild_id);
		if (!DataBucket::GetData(cooldown_key).empty()) {
			c->Message(Chat::Red, "%s", fmt::format(
				"Your guild must wait {} before opening another PVP window.",
				PVPInstanceTimeLeft(Strings::ToUnsignedInt(DataBucket::GetDataRemaining(cooldown_key)))
			).c_str());
			return;
		}

		const auto penalty_key = fmt::format("guild_pvp_penalty:{}", guild_id);
		if (Zone::GuildPVPPenaltyActiveFor(guild_id)) {
			c->Message(Chat::Red, "%s", fmt::format(
				"Your guild's thread of time is still unsettled after an invasion ({} left). It cannot open a PVP window yet.",
				PVPInstanceTimeLeft(Strings::ToUnsignedInt(DataBucket::GetDataRemaining(penalty_key)))
			).c_str());
			return;
		}

		if (RuleB(Quarm, GuildPVPInstanceRequirePhaseOne) && !GuildPhaseOneAvailable(guild_id)) {
			c->Message(Chat::Red, "A PVP window can only be opened while your guild's Plane of Time Phase 1 is available (no phase 3 checkpoint this cycle and Phase 1 not already cleared).");
			return;
		}

		const int challenge_minutes = RuleI(Quarm, GuildPVPChallengeMinutes);
		if (Strings::ToLower(sep->arg[2]) != "confirm") {
			c->Message(Chat::Yellow, "%s", fmt::format(
				"Opening a PVP window cannot be undone and lasts 24 hours. For the first {} minutes other guilds may invade and try to take your thread of time by completing a Phase 1 trial with enough of them alive.",
				challenge_minutes
			).c_str());
			c->Message(Chat::Yellow, "%s", fmt::format(
				"If you hold them off, invaders are barred and your instance is yours alone with double loot rolls. If they win, your instance opens to anyone, the invaders are marked as targets, and your guild cannot start a new attempt for {} hours.",
				RuleI(Quarm, GuildPVPClaimPenaltyHours)
			).c_str());
			c->Message(Chat::Yellow, "Everyone now inside your guild's Plane of Time, including your own raid, will be drawn out to Plane of Tranquility within seconds and must re-enter. Time B ends an attempt that stays empty for 10 minutes.");
			c->Message(Chat::Yellow, "To open the window, type: #pvpinstance start confirm");
			return;
		}

		// Forget any earlier window's claim and markings, then open the window and its challenge period.
		DataBucket::DeleteData(fmt::format("guild_pvp_claim:{}", guild_id));
		database.QueryDatabase(fmt::format(
			"DELETE FROM `data_buckets` WHERE `key` LIKE 'pvp_instance_marked:%' AND `value` = '{}'", guild_id));
		DataBucket::SetData(key, c->GetCleanName(), std::to_string(PVP_INSTANCE_SECONDS));
		DataBucket::SetData(fmt::format("guild_pvp_challenge:{}", guild_id), "1", std::to_string(challenge_minutes * 60));

		const int cooldown_hours = RuleI(Quarm, GuildPVPInstanceCooldownHours);
		if (cooldown_hours > 0) {
			DataBucket::SetData(cooldown_key, "1", std::to_string(cooldown_hours * 3600));
		}

		const std::string announcement = fmt::format(
			"{} has opened your guild's thread of time to challenge. For the next {} minutes other guilds may invade. Hold them off and your instance is yours alone with double loot. "
			"Everyone inside will be drawn out and must enter again.",
			c->GetCleanName(), challenge_minutes
		);
		worldserver.SendChannelMessage("Druzzil_Ro", ChatChannel_Guild, guild_id, 0, 100, announcement.c_str());

		// Server-wide notice to every player, in the same style as the quake announcement, so other guilds know the
		// window is open. AccountStatus::Player (0) means all players receive it.
		const std::string guild_name = guild_mgr.GetGuildNameByID(guild_id);
		worldserver.SendEmoteMessage(0, 0, AccountStatus::Player, Chat::Red, "%s", fmt::format(
			"Druzzil Ro's voice echoes in your mind, 'The thread of time frays. <{}> has opened its Plane of Time to challenge for the next {} minutes.'",
			guild_name, challenge_minutes).c_str());
		worldserver.SendEmoteMessage(0, 0, AccountStatus::Player, Chat::Yellow, "%s", fmt::format(
			"Any guild may invade and take it by completing a Phase 1 trial with {} invaders alive in its lane. Use #pvpinstance list and #pvpinstance join <guild name>.",
			RuleI(Quarm, GuildPVPInvaderWinCount)).c_str());
		return;
	}

	if (sub == "list") {
		auto results = database.QueryDatabase(
			"SELECT `key`, `expires` FROM data_buckets "
			"WHERE `key` LIKE 'guild_pvp_instance:%' AND (`expires` > UNIX_TIMESTAMP() OR `expires` = 0)"
		);
		if (!results.Success() || results.RowCount() == 0) {
			c->Message(Chat::White, "No guild PVP windows are open.");
			return;
		}
		c->Message(Chat::Lime, "Open guild PVP windows:");
		const time_t now = time(nullptr);
		for (auto row : results) {
			const std::string key = row[0];
			const auto colon = key.find(':');
			if (colon == std::string::npos) continue;
			const uint32 guild_id = Strings::ToUnsignedInt(key.substr(colon + 1));
			const long long expires = Strings::ToBigInt(row[1]);
			const std::string name = guild_mgr.GetGuildNameByID(guild_id);
			c->Message(Chat::White, "%s", fmt::format(
				"{} - {} ({} left)", name.empty() ? "Unknown guild" : name,
				PVPStateLabel(Zone::GuildPVPStateFor(guild_id)),
				PVPInstanceTimeLeft(expires > now ? static_cast<uint32>(expires - now) : 0)
			).c_str());
		}
		return;
	}

	if (sub == "join") {
		if (!sep->arg[2][0]) {
			PVPInstanceUsage(c);
			return;
		}
		const uint32 guild_id = guild_mgr.GetGuildIDByName(sep->argplus[2]);
		if (guild_id <= 1 || guild_id == GUILD_NONE) {
			c->Message(Chat::Red, "That guild does not have an open PVP window. Use #pvpinstance list.");
			return;
		}
		const GuildPVPState state = Zone::GuildPVPStateFor(guild_id);
		if (state == GuildPVPState::None) {
			c->Message(Chat::Red, "That guild does not have an open PVP window. Use #pvpinstance list.");
			return;
		}
		if (state == GuildPVPState::Held) {
			c->Message(Chat::Red, "That guild held its thread of time. Its instance is closed to invaders until the window ends.");
			return;
		}
		if (guild_id == c->GuildID()) {
			c->Message(Chat::Red, "Your own guild's instance is entered the normal way.");
			return;
		}
		c->SetPVPInstanceTarget(guild_id);
		c->Message(Chat::Red, "%s", fmt::format(
			"You will arrive in {}'s instance when you next enter the Plane of Time. {} "
			"The normal Plane of Time entry rules still apply at the door (level, zone flag, or a qualifying raid). "
			"This lasts until their window closes.",
			guild_mgr.GetGuildNameByID(guild_id),
			state == GuildPVPState::Challenge
				? "You may fight the host and anyone else inside. Complete a Phase 1 trial with enough invaders alive to take their thread of time."
				: "Invaders hold this instance. The marked invaders can be hunted by anyone, and may fight back."
		).c_str());
		return;
	}

	PVPInstanceUsage(c);
}
