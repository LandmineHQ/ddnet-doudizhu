#!/bin/sh
#
# Container entrypoint for the Dou Dizhu server.
#
# The image keeps the server data in `/opt/ddnet/server-data-template` and mounts
# `/opt/ddnet/data` from a volume, with the package directory's `data` pointing
# at it. Docker fills a named volume from the image only when it creates the
# volume, so a file deleted later, or a file that a new image adds to an existing
# volume, would otherwise stay missing forever.
#
# This script therefore walks the template before every start and copies what the
# data directory does not have:
#
#   * an existing regular file is never overwritten, not even when its content
#     differs, because the directory holds the operator's configuration and maps;
#   * a missing file is copied with `cp -p`, which keeps the unprivileged owner
#     the template has, and brings in files that the current image added since
#     the volume was created;
#   * `mapres` is created as an empty directory, since the server only uses it to
#     recognize the data directory and never reads a file inside it.
#
# A directory or symlink where the template has a file is an error: it would
# shadow the file the server expects. The script stops with a message instead of
# starting the server with a data directory it cannot trust.
#
# In the image the script starts as root because a fresh named volume is owned by
# root, so only root can add the entries it is missing. It changes nothing about
# entries that already exist and drops to the unprivileged account before the
# server runs, so the server itself never has root. Dropping the identity is not
# enough: `setpriv` keeps the environment, so the home directory has to be handed
# over explicitly, which is why the last block reads it from the passwd entry.
# Started as an ordinary user (the test suite does that) it only copies, which
# works as long as that user can write the data directory.
#
# `DOUDIZHU_TEMPLATE_DIR`, `DOUDIZHU_DATA_DIR` and `DOUDIZHU_RUN_USER` exist for
# the tests; the image needs none of them.

set -eu

TEMPLATE_DIR=${DOUDIZHU_TEMPLATE_DIR:-/opt/ddnet/server-data-template}
DATA_DIR=${DOUDIZHU_DATA_DIR:-/opt/ddnet/data}
RUN_USER=${DOUDIZHU_RUN_USER:-ddnet}

AM_ROOT=false
if [ "$(id -u)" = "0" ]; then
	AM_ROOT=true
fi

fail() {
	printf 'entrypoint: %s\n' "$*" >&2
	exit 1
}

# New entries belong to the account the server runs as; root can hand them over,
# an ordinary user already owns what it creates.
own() {
	if [ "${AM_ROOT}" = "true" ]; then
		chown "${RUN_USER}" "$1" || fail "cannot give $1 to ${RUN_USER}"
	fi
}

# Paths are listed relative to the template so that every operation below stays
# inside the two trees, whatever the template contains.
list() {
	(cd "${TEMPLATE_DIR}" && find . "$@" -print) | sed 's|^\./||' | sort
}

[ -d "${TEMPLATE_DIR}" ] || fail "the server data template is missing at ${TEMPLATE_DIR}"

# A volume, a bind mount and a plain directory are all handled the same way;
# creating the directory also covers a start with an empty bind mount.
if [ ! -d "${DATA_DIR}" ]; then
	mkdir -p "${DATA_DIR}" || fail "cannot create the data directory ${DATA_DIR}"
	own "${DATA_DIR}"
fi

# Directories first, so a nested file has somewhere to go and the empty `mapres`
# marker exists even though the template holds no file below it. The sorted list
# puts a parent before everything below it (the shorter prefix sorts first), so a
# plain `mkdir` suffices and each new directory can be handed to the run user on
# its own.
while IFS= read -r relative; do
	if [ -z "${relative}" ] || [ "${relative}" = "." ]; then
		continue
	fi
	target_path="${DATA_DIR}/${relative}"
	if [ -e "${target_path}" ] || [ -L "${target_path}" ]; then
		if [ ! -d "${target_path}" ] || [ -L "${target_path}" ]; then
			fail "${target_path} exists but is not a directory"
		fi
		continue
	fi
	case "${relative}" in
	*/*)
		parent_path="${DATA_DIR}/${relative%/*}"
		[ -d "${parent_path}" ] ||
			fail "the parent directory ${parent_path} was not created"
		;;
	esac
	mkdir "${target_path}" || fail "cannot create the directory ${target_path}"
	own "${target_path}"
	printf 'entrypoint: created %s\n' "${relative}"
done <<EOF
$(list -type d)
EOF

while IFS= read -r relative; do
	if [ -z "${relative}" ]; then
		continue
	fi
	target_path="${DATA_DIR}/${relative}"
	if [ -e "${target_path}" ] || [ -L "${target_path}" ]; then
		if [ ! -f "${target_path}" ] || [ -L "${target_path}" ]; then
			fail "${target_path} exists but is not a regular file"
		fi
		continue
	fi
	cp -p "${TEMPLATE_DIR}/${relative}" "${target_path}" ||
		fail "cannot copy ${relative} into ${DATA_DIR}"
	printf 'entrypoint: restored %s\n' "${relative}"
done <<EOF
$(list -type f)
EOF

# Persist the DDNet/Dou Dizhu SQLite database inside the named volume.
#
# The server resolves `sv_sqlite_file` (default `ddnet-server.sqlite`) against
# its save directory, `$USERDIR`, which is `$HOME/.local/share/ddnet`.
# `GetPath` only concatenates that directory with the filename, so the way to
# keep the file in the volume is to make `$HOME/.local/share/ddnet` a symlink
# to it. The server then writes the database, its WAL sidecar and its shared
# memory file into the volume while still logging the usual `$USERDIR` path.
#
# The migration is idempotent and never overwrites a database that is already
# in the volume:
#   * the link already exists: nothing to do;
#   * an older image left a real directory: move `ddnet-server.sqlite`, `-wal`
#     and `-shm` into the volume, then replace the directory with the link;
#   * nothing is there yet: create the parents and the link.
link_database_into_volume() {
	run_home=$1
	legacy_dir="${run_home}/.local/share/ddnet"
	legacy_db="${legacy_dir}/ddnet-server.sqlite"
	target_dir="${DATA_DIR}"

	# A previous start already linked the directory: leave it alone.
	if [ -L "${legacy_dir}" ]; then
		return 0
	fi

	# The link points at the volume, so its parent directory must exist. Create
	# it as the run user so the server can write its database there.
	mkdir -p "${run_home}/.local/share" ||
		fail "cannot create the parent directory of ${legacy_dir}"
	own "${run_home}/.local"
	own "${run_home}/.local/share"

	# Some shells (MSYS/Git Bash on Windows without symlink support) emulate
	# `ln -s` by copying the target directory. That would silently duplicate the
	# volume and make the next start refuse the copy as an unknown legacy
	# directory, so probe once and keep the old layout when no real link works.
	probe="${run_home}/.local/share/.ddnet-link-probe-$$"
	rm -f "${probe}" 2>/dev/null || true
	if ! ln -s "${target_dir}" "${probe}" 2>/dev/null || [ ! -L "${probe}" ]; then
		rm -rf "${probe}" 2>/dev/null || true
		printf 'entrypoint: symbolic links are not supported; database stays in %s\n' "${legacy_dir}"
		return 0
	fi
	rm -f "${probe}" 2>/dev/null || true

	if [ -d "${legacy_dir}" ]; then
		# An older image wrote a real directory. Move the database files out of it
		# before replacing it, but never clobber a database that is already in the
		# volume: that is the current one.
		for suffix in "" "-wal" "-shm"; do
			legacy_file="${legacy_db}${suffix}"
			target_file="${target_dir}/ddnet-server.sqlite${suffix}"
			if [ ! -f "${legacy_file}" ]; then
				continue
			fi
			if [ -e "${target_file}" ]; then
				# The volume already holds this file (it is the current database).
				# Keep it untouched, and move the older copy aside inside the volume
				# instead of deleting it.
				mv "${legacy_file}" "${target_file}.legacy" ||
					fail "cannot move ${legacy_file} aside into the volume"
				own "${target_file}.legacy"
				printf 'entrypoint: kept existing %s; older copy saved as %s\n' "${target_file}" "${target_file}.legacy"
				continue
			fi
			mv "${legacy_file}" "${target_file}" ||
				fail "cannot move ${legacy_file} into the volume"
			own "${target_file}"
			printf 'entrypoint: moved %s into the volume\n' "${legacy_file}"
		done
		# Only remove the directory when it is now empty; anything else in it was
		# not ours to move, and deleting it would lose data.
		rmdir "${legacy_dir}" 2>/dev/null || true
	fi

	# A leftover directory that still holds files we did not move is not ours to
	# delete; linking over it would hide its contents. Stop instead.
	if [ -e "${legacy_dir}" ] && [ -d "${legacy_dir}" ] && [ "$(ls -A "${legacy_dir}" 2>/dev/null)" ]; then
		fail "${legacy_dir} is a directory with files we cannot move into the volume"
	fi
	rmdir "${legacy_dir}" 2>/dev/null || true

	ln -s "${target_dir}" "${legacy_dir}" ||
		fail "cannot link ${legacy_dir} to ${target_dir}"
	printf 'entrypoint: linked %s to %s\n' "${legacy_dir}" "${target_dir}"
}

# The server must not keep the privileges this script needed for the volume.
#
# `setpriv` changes the identity but not the environment, so the server would
# keep the `HOME` of the account the entrypoint started as and write its user
# directory there; as root that is `/root`, which the unprivileged account cannot
# create, and the server exits with `failed to initialize storage` before it
# serves anything. The home directory therefore comes from the passwd entry of
# the run user instead of a path repeated here, and the server gets it through
# `env`.
if [ "${AM_ROOT}" = "true" ]; then
	run_home=$(getent passwd "${RUN_USER}" | cut -d: -f6)
	[ -n "${run_home}" ] ||
		fail "cannot determine the home directory of ${RUN_USER}"
	[ -d "${run_home}" ] ||
		fail "the home directory ${run_home} of ${RUN_USER} is missing"
	link_database_into_volume "${run_home}"
	exec setpriv --reuid "${RUN_USER}" --regid "${RUN_USER}" --init-groups \
		env HOME="${run_home}" ./DDNet-Server "$@"
fi

# The ordinary user branch, used by the tests and by an image started with
# `--user`: the link goes wherever HOME points.
if [ -n "${HOME:-}" ]; then
	link_database_into_volume "${HOME}"
fi

exec ./DDNet-Server "$@"
