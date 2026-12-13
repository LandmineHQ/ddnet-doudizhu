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
#define DOUDIZHU_VERSION "v0.0.1-beta0"
#define DOUDIZHU_VERSION_LABEL "Dou Dizhu " DOUDIZHU_VERSION " / DDNet " GAME_RELEASE_VERSION

// The skin host is also the documentation site. The join messages point at the
// same base as `sv_ddz_skin_download_url`, so a fresh clone needs neither a
// second web server nor a token. The build publishes these exact paths.
#define DOUDIZHU_SKIN_URL "https://landminehq.github.io/ddnet-doudizhu/skins/"
#define DOUDIZHU_ASSETS_URL "https://landminehq.github.io/ddnet-doudizhu/downloads/doudizhu-assets.zip"
#define DOUDIZHU_DOCS_URL "https://landminehq.github.io/ddnet-doudizhu/doudizhu/quick-start"

#endif
