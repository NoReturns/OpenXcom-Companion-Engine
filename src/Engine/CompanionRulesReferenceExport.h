#pragma once
/*
 * Open X-Com Companion — manual equipment rules reference export (M1-WP5).
 */
#include <string>

namespace OpenXcom
{

class SavedGame;
class Mod;

class CompanionRulesReferenceExport
{
public:
	/// Rules reference content captured on the game thread; writing it needs no game objects.
	struct Prepared
	{
		std::string destPath;
		std::string jsonUtf8;
		std::string logSuffix;
	};
	static bool snapshotPathConfigured();
	static bool tryExport(SavedGame *save, Mod *mod);
	/// Builds the rules reference from @p save and @p mod without writing it (R04-02).
	static bool prepare(SavedGame *save, Mod *mod, Prepared *out);
};

} // namespace OpenXcom
