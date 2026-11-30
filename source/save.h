// Save.cs: options and level record (key=value text).
#pragma once
#include <map>
#include <set>
#include <string>

struct LevelRecord
{
	std::string id = "0_FORSAKEN_CITY";
	int checkpoint = 0;                       // checkpoint index (0 = Start)
	std::set<std::string> strawberries;       // ids "map/n" (like the original: "{map}/{counter}")
	std::set<std::string> completedSubMaps;
	std::map<std::string, int> flags;         // GRANNY, THEO, BADELINE...
	int deaths = 0;
	double time = 0;                          // seconds

	int GetFlag(const std::string& name) const { auto it = flags.find(name); return it == flags.end() ? 0 : it->second; }
	void IncFlag(const std::string& name) { flags[name] = GetFlag(name) + 1; }
};

struct SaveData
{
	bool zGuide = true;
	bool speedrunTimer = false;
	int musicVolume = 10;          // 0..10
	int sfxVolume = 10;
	int invertCamera = 0;          // 0 none, 1 X, 2 Y, 3 both
	bool fps30 = false;            // cap at 30 frames per second
	LevelRecord record;

	bool Load();
	bool Write() const;
	void EraseRecord() { record = LevelRecord(); }
};

extern SaveData Save;
