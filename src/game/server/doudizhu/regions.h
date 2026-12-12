#ifndef GAME_SERVER_DOUDIZHU_REGIONS_H
#define GAME_SERVER_DOUDIZHU_REGIONS_H

#include <base/vmath.h>

namespace doudizhu
{
// The map is split into three rooms that never overlap in world space. Each
// room has one anchor: the client always draws the local tee in the centre of
// the screen, so every projected object is placed relative to the anchor of the
// room its viewer is in.
//
// The tile generator (tools/doudizhu/make_map.py) uses the same numbers. They
// are far apart on purpose: a stray card or avatar of one room can then never
// be mistaken for an object of another room, and a spectator standing in the
// lobby cannot see the table through a hole in the wall.
enum class ERegion : unsigned char
{
	RESOURCE = 0,
	LOBBY,
	TABLE,
};

constexpr vec2 RESOURCE_ORIGIN = vec2(-4096.0f, 0.0f);
constexpr vec2 LOBBY_ORIGIN = vec2(0.0f, 0.0f);
constexpr vec2 TABLE_ORIGIN = vec2(4096.0f, 0.0f);

inline vec2 RegionOrigin(ERegion Region)
{
	switch(Region)
	{
	case ERegion::RESOURCE: return RESOURCE_ORIGIN;
	case ERegion::TABLE: return TABLE_ORIGIN;
	case ERegion::LOBBY:
	default: return LOBBY_ORIGIN;
	}
}

inline const char *RegionName(ERegion Region)
{
	switch(Region)
	{
	case ERegion::RESOURCE: return "resource";
	case ERegion::TABLE: return "table";
	case ERegion::LOBBY:
	default: return "lobby";
	}
}

} // namespace doudizhu

#endif // GAME_SERVER_DOUDIZHU_REGIONS_H
