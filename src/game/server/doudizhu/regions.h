#ifndef GAME_SERVER_DOUDIZHU_REGIONS_H
#define GAME_SERVER_DOUDIZHU_REGIONS_H

#include <base/vmath.h>

namespace doudizhu
{
// The map is split into five rooms that never overlap in world space. Each room
// has one anchor: the client always draws the local tee in the centre of the
// screen, so every projected object is placed relative to the anchor of the room
// its viewer is in.
//
// The tile generator (tools/doudizhu/make_map.py) uses the same numbers. They
// are far apart on purpose: a stray card or avatar of one room can then never
// be mistaken for an object of another room, and a spectator standing in the
// lobby cannot see the table through a hole in the wall.
//
// Every origin is a positive world coordinate. That is a hard requirement, not
// a preference: `CCollision::GetTile` and `GetPureMapIndex` divide the world
// position by the tile size directly (src/game/collision.cpp:311-322, :833-838)
// and clamp the result to the map bounds, so the runtime tile index is
// floor(world / 32) with no offset. The generator therefore writes tiles at the
// unshifted index, and a room placed at a negative x would read the tile row of
// x / 32 <= 0, i.e. the solid border, and pin the character in place.
enum class ERegion : unsigned char
{
	RESOURCE = 0,
	LOBBY,
	TABLE,
	// The card code room between the resource list and the lobby. Like the
	// table it is one solid block of tiles: the character answers with the
	// cursor, never by walking.
	VERIFICATION,
	// The entry language selection room. Also one solid block of tiles: the
	// viewer picks the left or right countryball with the cursor.
	LANGUAGE,
};

// Tile (48, 32), (176, 32), (304, 32), (432, 32) and (560, 32) of the 608x100 grid.
constexpr vec2 RESOURCE_ORIGIN = vec2(1536.0f, 1024.0f);
constexpr vec2 LOBBY_ORIGIN = vec2(5632.0f, 1024.0f);
constexpr vec2 TABLE_ORIGIN = vec2(9728.0f, 1024.0f);
constexpr vec2 VERIFICATION_ORIGIN = vec2(13824.0f, 1024.0f);
constexpr vec2 LANGUAGE_ORIGIN = vec2(17920.0f, 1024.0f);

inline vec2 RegionOrigin(ERegion Region)
{
	switch(Region)
	{
	case ERegion::RESOURCE: return RESOURCE_ORIGIN;
	case ERegion::TABLE: return TABLE_ORIGIN;
	case ERegion::VERIFICATION: return VERIFICATION_ORIGIN;
	case ERegion::LANGUAGE: return LANGUAGE_ORIGIN;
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
	case ERegion::VERIFICATION: return "verification";
	case ERegion::LANGUAGE: return "language";
	case ERegion::LOBBY:
	default: return "lobby";
	}
}

} // namespace doudizhu

#endif // GAME_SERVER_DOUDIZHU_REGIONS_H
