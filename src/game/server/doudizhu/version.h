#ifndef GAME_SERVER_DOUDIZHU_VERSION_H
#define GAME_SERVER_DOUDIZHU_VERSION_H

#include <game/version.h>

// The Dou Dizhu mod version is separate from the DDNet version so a join
// message can report both. Bump it together with the git tag that publishes a
// release.
//
// This header is server only on purpose: the join messages and `/info` read it,
// while the client side of the repository is not part of this mod and must stay
// untouched.
#define DOUDIZHU_VERSION "v0.0.1-beta17"
#define DOUDIZHU_VERSION_LABEL "Dou Dizhu " DOUDIZHU_VERSION " / DDNet " GAME_RELEASE_VERSION

// The skin host is also the documentation site. The join messages fall back to
// these bases when `sv_ddz_skin_download_url` or
// `sv_ddz_skin_community_download_url` is unset, so a fresh clone needs neither a
// second web server nor a token. The build publishes these exact paths.
//
// The site serves the skins one file at a time, which is what the client asks
// for. The packed skin and map archive is a release asset, so `ASSETS_URL`
// points at the releases page instead of a file under the site.
#define DOUDIZHU_SKIN_URL "https://landminehq.github.io/ddnet-doudizhu/skins/"
#define DOUDIZHU_SKIN_COMMUNITY_URL "https://landminehq.github.io/ddnet-doudizhu/skins/community/"
#define DOUDIZHU_ASSETS_URL "https://github.com/LandmineHQ/ddnet-doudizhu/releases"
#define DOUDIZHU_DOCS_URL "https://landminehq.github.io/ddnet-doudizhu/doudizhu/quick-start"

#endif
