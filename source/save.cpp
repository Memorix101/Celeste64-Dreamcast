#include "save.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <kos.h>
#include <kos/mutex.h>
#include <kos/cond.h>
#include <dc/maple.h>
#include <dc/vmufs.h>
#include <dc/vmu_pkg.h>
#include "vmu_icon.h"   // tools/vmu_icon.py from meta/icon.png

void logf_(const char* fmt, ...);

SaveData Save;

// The save is a key=value text inside a VMU package (CELESTE64 on the first memory card found).
// Writing a VMU takes a noticeable fraction of a second, so Write() only hands the text to a
// background thread; the newest text wins if several writes come in at once.
static const char* VmuFile = "CELESTE64";

// ---------------------------------------------------------------- text format
static std::string serialize(const SaveData& s)
{
	std::string out;
	char line[160];
	auto add = [&](const char* fmt, auto... args) { snprintf(line, sizeof(line), fmt, args...); out += line; };
	add("zguide=%d\ntimer=%d\nmusic=%d\nsfx=%d\ninvert=%d\nfps30=%d\n", s.zGuide, s.speedrunTimer, s.musicVolume,
		s.sfxVolume, s.invertCamera, s.fps30);
	add("level=%s\ncheckpoint=%d\ndeaths=%d\ntime=%.3f\n", s.record.id.c_str(), s.record.checkpoint, s.record.deaths, s.record.time);
	for (auto& v : s.record.strawberries) add("strawb=%s\n", v.c_str());
	for (auto& v : s.record.completedSubMaps) add("submap=%s\n", v.c_str());
	for (auto& kv : s.record.flags) add("flag=%s:%d\n", kv.first.c_str(), kv.second);
	return out;
}

static void deserialize(SaveData& s, const char* text, size_t len)
{
	std::string all(text, len);
	size_t pos = 0;
	while (pos < all.size())
	{
		size_t nl = all.find('\n', pos);
		if (nl == std::string::npos) nl = all.size();
		std::string line = all.substr(pos, nl - pos);
		pos = nl + 1;
		while (!line.empty() && line.back() == '\r') line.pop_back();
		size_t eq = line.find('=');
		if (eq == std::string::npos) continue;
		std::string key = line.substr(0, eq), value = line.substr(eq + 1);
		int iv = atoi(value.c_str());
		if (key == "zguide") s.zGuide = iv != 0;
		else if (key == "timer") s.speedrunTimer = iv != 0;
		else if (key == "music") s.musicVolume = iv;
		else if (key == "sfx") s.sfxVolume = iv;
		else if (key == "invert") s.invertCamera = iv;
		else if (key == "fps30") s.fps30 = iv != 0;
		else if (key == "level") s.record.id = value;
		else if (key == "checkpoint") s.record.checkpoint = iv;
		else if (key == "strawb") s.record.strawberries.insert(value.find('/') == std::string::npos ? "1/" + value : value);
		else if (key == "submap") s.record.completedSubMaps.insert(value);
		else if (key == "deaths") s.record.deaths = iv;
		else if (key == "time") s.record.time = atof(value.c_str());
		else if (key == "flag")
		{
			size_t colon = value.find(':');
			if (colon != std::string::npos)
				s.record.flags[value.substr(0, colon)] = atoi(value.c_str() + colon + 1);
		}
	}
}

// ---------------------------------------------------------------- VMU
static maple_device_t* findVmu()
{
	for (int i = 0;; i++)
	{
		maple_device_t* dev = maple_enum_type(i, MAPLE_FUNC_MEMCARD);
		if (!dev) return nullptr;
		if (dev->valid) return dev;
	}
}

static bool writeVmu(const std::string& text)
{
	maple_device_t* dev = findVmu();
	if (!dev) { logf_("save: no VMU\n"); return false; }
	vmu_pkg_t pkg = {};
	strcpy(pkg.desc_short, "Celeste 64");
	strcpy(pkg.desc_long, "Celeste 64 save data");
	strcpy(pkg.app_id, "Celeste64 DC");
	memcpy(pkg.icon_pal, VmuIconPal, sizeof(pkg.icon_pal));
	pkg.icon_cnt = 1;
	pkg.icon_anim_speed = 0;
	pkg.icon_data = (uint8_t*)VmuIconData;   // only read
	pkg.eyecatch_type = VMUPKG_EC_NONE;
	pkg.data_len = (int)text.size();
	pkg.data = (const uint8_t*)text.data();
	uint8_t* buf = nullptr;
	int size = 0;
	if (vmu_pkg_build(&pkg, &buf, &size) < 0 || !buf) { logf_("save: vmu_pkg_build failed\n"); return false; }
	const int r = vmufs_write(dev, VmuFile, buf, size, VMUFS_OVERWRITE);
	free(buf);
	if (r < 0) { logf_("save: VMU write failed (full?)\n"); return false; }
	logf_("save: written to the VMU (%d bytes)\n", size);
	return true;
}

static bool readVmu(SaveData& s)
{
	maple_device_t* dev = findVmu();
	if (!dev) return false;
	void* data = nullptr;
	int size = 0;
	if (vmufs_read(dev, VmuFile, &data, &size) < 0 || !data) return false;
	vmu_pkg_t pkg;
	bool ok = vmu_pkg_parse((uint8_t*)data, size, &pkg) == 0;
	if (ok) deserialize(s, (const char*)pkg.data, pkg.data_len);
	free(data);
	return ok;
}

// ---------------------------------------------------------------- writer thread
static mutex_t lock = MUTEX_INITIALIZER;
static condvar_t wake = COND_INITIALIZER;
static std::string pending;
static bool havePending;
static kthread_t* writer;

static void* writerThread(void*)
{
	for (;;)
	{
		mutex_lock(&lock);
		while (!havePending) cond_wait(&wake, &lock);
		std::string text;
		text.swap(pending);
		havePending = false;
		mutex_unlock(&lock);
		writeVmu(text);
	}
	return nullptr;
}

bool SaveData::Load()
{
	if (!readVmu(*this)) { logf_("save: none on the VMU\n"); return false; }
	logf_("save loaded: checkpoint %d, %d strawberries, %d deaths\n", record.checkpoint, (int)record.strawberries.size(), record.deaths);
	return true;
}

bool SaveData::Write() const
{
	std::string text = serialize(*this);
	mutex_lock(&lock);
	if (!writer)
	{
		kthread_attr_t attr = {};
		attr.prio = PRIO_DEFAULT + 1;   // below the game
		attr.label = "save";
		writer = thd_create_ex(&attr, writerThread, nullptr);
	}
	pending.swap(text);
	havePending = true;
	cond_signal(&wake);
	mutex_unlock(&lock);
	return writer != nullptr;
}
