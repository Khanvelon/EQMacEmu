#include "../client.h"
#include "../worldserver.h"
#include "../zone.h"
#include "../data_bucket.h"
#include "../guild_mgr.h"
#include "../../common/guilds.h"
#include "../../common/servertalk.h"
#include "../../common/strings.h"
#include <ctime>

extern WorldServer worldserver;

// Guild PVP windows for Plane of Time instances.
//   #pvpinstance start             guild leader: open a 24 hour PVP window for your guild's Plane of Time instances
//   #pvpinstance list              show guilds whose PVP window is open
//   #pvpinstance join <guild>      consent to enter that guild's PVP instance (valid 24 hours)
//
// State lives in data buckets, which expire on their own:
//   guild_pvp_instance:<guild_id>        window is open (value = who opened it), expires after 24h
//   guild_pvp_instance_cd:<guild_id>     optional cooldown, see Quarm:GuildPVPInstanceCooldownHours
//   pvp_instance_target:<character_id>   guild a player has chosen to enter, see Client::GetPVPInstanceTarget()
// Zone::RefreshGuildPVPInstance() (zone.cpp) notices the bucket and flips the instance into PVP.

namespace {
constexpr int PVP_INSTANCE_SECONDS = 24 * 60 * 60;

void PVPInstanceUsage(Client *c)
{
	c->Message(Chat::White, "#pvpinstance start - (guild leader) open a 24 hour PVP window for your guild's Plane of Time instances, once phase 3 of the current cycle is complete. It asks for confirmation and cannot be ended early.");
	c->Message(Chat::White, "#pvpinstance list - show guilds whose PVP window is open");
	c->Message(Chat::White, "#pvpinstance join <guild name> - choose a PVP instance to enter. Enter Plane of Time as usual; you will arrive in that guild's instance.");
}

std::string PVPInstanceTimeLeft(uint32 seconds)
{
	return fmt::format("{}h {}m", seconds / 3600, (seconds % 3600) / 60);
}

// The Plane of Time controller (NPC 223077 in potimeb) keeps each guild's timeline in quest globals. When the final
// phase 3 pair falls it marks the guild's fixed cycle as a checkpoint: "<started>;<ends>;<1 or 0>".
// A guild may open a PVP window only while its current cycle has that checkpoint (rule GuildPVPInstanceRequirePhaseThree).
constexpr uint32 PVP_TIME_CONTROLLER_NPC = 223077;
constexpr uint32 PVP_TIME_CONTROLLER_ZONE = 223;

bool GuildTimeCheckpointReached(uint32 guild_id)
{
	auto results = database.QueryDatabase(fmt::format(
		"SELECT c.`value` FROM `quest_globals` g JOIN `quest_globals` c "
		"ON c.`charid` = g.`charid` AND c.`npcid` = g.`npcid` AND c.`zoneid` = g.`zoneid` "
		"AND c.`name` = CONCAT('time_cycle_', SUBSTRING(g.`name`, 12)) "
		"WHERE g.`charid` = 0 AND g.`npcid` = {} AND g.`zoneid` = {} "
		"AND g.`name` LIKE 'time_guild_%' AND g.`value` = '{}' "
		"AND (g.`expdate` = 0 OR g.`expdate` IS NULL OR g.`expdate` > UNIX_TIMESTAMP()) "
		"AND (c.`expdate` = 0 OR c.`expdate` IS NULL OR c.`expdate` > UNIX_TIMESTAMP())",
		PVP_TIME_CONTROLLER_NPC, PVP_TIME_CONTROLLER_ZONE, guild_id
	));
	if (!results.Success()) {
		return false;
	}

	const long long now = static_cast<long long>(time(nullptr));
	for (auto row : results) {
		unsigned long long started = 0, ends = 0;
		int checkpoint = 0;
		if (row[0] && sscanf(row[0], "%llu;%llu;%d", &started, &ends, &checkpoint) == 3 &&
			checkpoint == 1 && static_cast<long long>(ends) > now) {
			return true;
		}
	}
	return false;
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

		if (RuleB(Quarm, GuildPVPInstanceRequirePhaseThree) && !GuildTimeCheckpointReached(guild_id)) {
			c->Message(Chat::Red, "Your guild must complete phase 3 of its current Plane of Time cycle before it can open a PVP window.");
			return;
		}

		if (Strings::ToLower(sep->arg[2]) != "confirm") {
			c->Message(Chat::Yellow, "Opening a PVP window cannot be undone and lasts 24 hours. Anyone may invade, and anyone inside can harm anyone else, including your own guild.");
			c->Message(Chat::Yellow, "Everyone now inside your guild's Plane of Time, including your own raid, will be drawn out to Plane of Tranquility within seconds and must re-enter. Time B ends an attempt that stays empty for 10 minutes.");
			c->Message(Chat::Yellow, "To open the window, type: #pvpinstance start confirm");
			return;
		}

		DataBucket::SetData(key, c->GetCleanName(), std::to_string(PVP_INSTANCE_SECONDS));

		const int cooldown_hours = RuleI(Quarm, GuildPVPInstanceCooldownHours);
		if (cooldown_hours > 0) {
			DataBucket::SetData(cooldown_key, "1", std::to_string(cooldown_hours * 3600));
		}

		const std::string announcement = fmt::format(
			"{} has opened your guild's thread of time to strife. For the next 24 hours your Plane of Time instances are PVP, "
			"and other guilds may enter. Everyone inside will be drawn out and must enter again.",
			c->GetCleanName()
		);
		worldserver.SendChannelMessage("Druzzil_Ro", ChatChannel_Guild, guild_id, 0, 100, announcement.c_str());

		// Server-wide notice to every player, in the same style as the quake announcement, so other guilds know
		// the window is open. AccountStatus::Player (0) means all players receive it.
		const std::string guild_name = guild_mgr.GetGuildNameByID(guild_id);
		worldserver.SendEmoteMessage(0, 0, AccountStatus::Player, Chat::Red, "%s", fmt::format(
			"Druzzil Ro's voice echoes in your mind, 'The thread of time frays. <{}> has opened its Plane of Time to strife for the next 24 hours.'",
			guild_name).c_str());
		worldserver.SendEmoteMessage(0, 0, AccountStatus::Player, Chat::Yellow, "%s",
			"Any guild may invade. Use #pvpinstance list to see open windows and #pvpinstance join <guild name> to choose one.");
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
				"{} - {} left", name.empty() ? "Unknown guild" : name,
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
		if (guild_id <= 1 || guild_id == GUILD_NONE || !Zone::GuildPVPInstanceEnabledFor(guild_id)) {
			c->Message(Chat::Red, "That guild does not have an open PVP window. Use #pvpinstance list.");
			return;
		}
		if (guild_id == c->GuildID()) {
			c->Message(Chat::Red, "Your own guild's instance is entered the normal way.");
			return;
		}
		c->SetPVPInstanceTarget(guild_id);
		c->Message(Chat::Red, "%s", fmt::format(
			"You will arrive in {}'s PVP instance when you next enter the Plane of Time. Anyone inside, including their guild and yours, can harm you. "
			"The normal Plane of Time entry rules still apply at the door (level, zone flag, or a qualifying raid). "
			"This lasts until their window closes.",
			guild_mgr.GetGuildNameByID(guild_id)
		).c_str());
		return;
	}

	PVPInstanceUsage(c);
}
