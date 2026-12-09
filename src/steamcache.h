#pragma once

// AGameMod::GetGameModInfoFromFile matches a mod folder to its workshop item by asking
// Steam for every subscribed item's state and install folder, once per mod, so a mod list
// rebuild makes (subscribed items x installed mods) Steam calls. While a rebuild runs, the
// answers are taken from Steam once and reused for every mod.
namespace steamcache
{
	// Puts the cache in front of the ISteamUGC interface the game uses, once it exists.
	void attach();

	// Caching is on for the calling thread while a scope is alive; each scope starts empty
	// so downloads finished between rebuilds are seen.
	class RebuildScope
	{
	public:
		RebuildScope();
		~RebuildScope();
	};
}
