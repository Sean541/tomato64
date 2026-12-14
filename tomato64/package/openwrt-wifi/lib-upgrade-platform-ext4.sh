# Tomato64 ext4/block-device platform hooks for OpenWrt stage2/do_stage2
# (installed as /lib/upgrade/platform.sh on non-UBI targets).
# Sourced by both /lib/upgrade/stage2 (to collect RAMFS_COPY_BIN) and
# /lib/upgrade/do_stage2 (after pivoting into RAM_ROOT).

RAMFS_COPY_BIN="$RAMFS_COPY_BIN zstd comm mktemp blockdev e2fsck kexec"

platform_check_image() {
	# Pre-flight validation happens in /sbin/upgrade (upgrade_ext4) prior to pivot.
	return 0
}

platform_pre_upgrade() {
	# Runs inside stage2 AFTER kill_remaining has stopped all remaining
	# processes so any sub-mounts previously pinned by dying daemons unmount cleanly.
	swapoff -a 2>/dev/null
	command -v losetup >/dev/null 2>&1 && losetup -D 2>/dev/null
	sync

	local mp
	awk '
		$2 ~ /^\/(var\/lib\/docker|tmp\/mnt\/|mnt\/|cifs[12]($|\/)|opt($|\/)|nvram($|\/)|jffs($|\/))/ {
			print length($2), $2
		}
	' /proc/mounts | sort -rn | cut -d' ' -f2- | while IFS= read -r mp; do
		[ -n "$mp" ] || continue
		umount "$mp" 2>/dev/null || echo "Tomato64: WARNING: pre-pivot umount failed on $mp"
	done
	sync
}

platform_do_upgrade() {
	local img="${1:-}"
	local env_file="${T64_UPGRADE_ENV:-/tmp/tomato64-upgrade.env}"

	cd / 2>/dev/null

	if [ ! -r "$env_file" ]; then
		_t64_ext4_die "Tomato64: missing upgrade env '$env_file' - rebooting"
	fi
	. "$env_file"
	[ -n "$img" ] || img="$IMG"

	if [ -z "$img" ] || [ ! -s "$img" ] || [ -z "$ROOT_DEV" ] || [ -z "$ROOT_BDEV" ]; then
		_t64_ext4_die "Tomato64: invalid ext4 upgrade context - rebooting"
	fi

	# Wait for the kernel to tear down the old root ext4 superblock after
	# stage2's lazy `umount -l /mnt`. Checking /sys/fs/ext4/<bdev> proves the
	# superblock has zero remaining references (unlike /proc/mounts).
	local i=0
	while [ -e "/sys/fs/ext4/$ROOT_BDEV" ] && [ "$i" -lt 15 ]; do
		umount /mnt 2>/dev/null
		sync
		sleep 1
		i=$((i + 1))
	done
	if [ -e "/sys/fs/ext4/$ROOT_BDEV" ]; then
		_t64_ext4_die "Tomato64: $ROOT_DEV still active in /sys/fs/ext4 after stage2 pivot - rebooting"
	fi
	echo "Tomato64: verified $ROOT_DEV superblock completely unmounted"

	# Optional offline filesystem repair if errors were previously recorded.
	if [ -f /tmp/.t64_root_had_errors ] && command -v e2fsck >/dev/null 2>&1; then
		echo "Tomato64: running offline e2fsck -pf on $ROOT_DEV"
		e2fsck -pf "$ROOT_DEV"
	fi

	mkdir -p /mnt/target
	if ! mount -t ext4 -o rw,noatime "$ROOT_DEV" /mnt/target; then
		_t64_ext4_die "Tomato64: failed to mount $ROOT_DEV rw at /mnt/target - rebooting"
	fi

	local CLEANUP_DIRS="/bin /sbin /lib /libexec /usr/bin /usr/sbin /usr/lib /usr/libexec /usr/share /boot /rom /www"
	local DISK_FILES ARCHIVE_LIST ARCHIVE_FILTERED TO_DELETE ZSTD_RC_FILE
	DISK_FILES="$(mktemp)"
	ARCHIVE_LIST="$(mktemp)"
	ARCHIVE_FILTERED="$(mktemp)"
	TO_DELETE="$(mktemp)"
	ZSTD_RC_FILE="$(mktemp)"

	(
		cd /mnt/target || exit 1
		for dir in $CLEANUP_DIRS; do
			local rel="${dir#/}"
			[ -d "$rel" ] && find "$rel" \( -type f -o -type l \)
		done
	) | sort > "$DISK_FILES"

	echo "Tomato64: extracting $img to $ROOT_DEV (/mnt/target)"
	local tar_rc zstd_rc
	{ zstd -dcf "$img"; echo "$?" >"$ZSTD_RC_FILE"; } | tar --warning=no-timestamp -xvf - -C /mnt/target > "$ARCHIVE_LIST"
	tar_rc=$?
	zstd_rc="$(cat "$ZSTD_RC_FILE" 2>/dev/null)"
	rm -f "$ZSTD_RC_FILE"
	if [ "$zstd_rc" != "0" ] || [ "$tar_rc" != "0" ]; then
		umount /mnt/target 2>/dev/null
		_t64_ext4_die "Tomato64: rootfs extraction failed (zstd=$zstd_rc tar=$tar_rc) - rebooting"
	fi

	for dir in $CLEANUP_DIRS; do
		local rel="${dir#/}"
		grep "^\./${rel}/" "$ARCHIVE_LIST"
	done | grep -v '/$' | sed 's|^\./||' | sort > "$ARCHIVE_FILTERED"

	comm -23 "$DISK_FILES" "$ARCHIVE_FILTERED" > "$TO_DELETE"
	while IFS= read -r filepath; do
		[ -n "$filepath" ] || continue
		[ "$filepath" = "rom/etc/iftab" ] && continue
		rm -f "/mnt/target/$filepath" 2>/dev/null
	done < "$TO_DELETE"

	for dir in $CLEANUP_DIRS; do
		local rel="${dir#/}"
		[ -d "/mnt/target/$rel" ] && find "/mnt/target/$rel" -mindepth 1 -type d -empty -delete 2>/dev/null
	done

	rm -f "$DISK_FILES" "$ARCHIVE_LIST" "$ARCHIVE_FILTERED" "$TO_DELETE"

	if [ "$RESET" = "1" ]; then
		echo "Tomato64: factory reset requested - clearing NVRAM"
		if [ -n "$NVRAM_DEV" ] && [ -b "$NVRAM_DEV" ]; then
			mkdir -p /mnt/nvram_reset
			if mount -t ext4 -o rw,noatime "$NVRAM_DEV" /mnt/nvram_reset; then
				rm -rf /mnt/nvram_reset/* /mnt/nvram_reset/.[!.]* 2>/dev/null
				sync
				if ! umount /mnt/nvram_reset 2>/dev/null; then
					mount -o remount,ro /mnt/nvram_reset 2>/dev/null
					sync
					umount /mnt/nvram_reset 2>/dev/null || echo "Tomato64: WARNING: failed to unmount $NVRAM_DEV"
				fi
			else
				echo "Tomato64: WARNING: could not mount $NVRAM_DEV to erase NVRAM"
			fi
			rmdir /mnt/nvram_reset 2>/dev/null
		else
			rm -rf /mnt/target/nvram/* /mnt/target/nvram/.[!.]* 2>/dev/null
		fi
	fi

	# Flash / update kernel or boot assets per model topology
	case "$KERN_MODE" in
		raw_dd)
			local src_kern="/mnt/target${KERN_FILE}"
			local kern_size kern_blocks
			[ -f "$src_kern" ] || {
				umount /mnt/target 2>/dev/null
				_t64_ext4_die "Tomato64: missing extracted kernel $src_kern - rebooting"
			}
			kern_size="$(wc -c < "$src_kern")"
			kern_blocks=$(( (kern_size + 511) / 512 ))
			if ! dd if="$src_kern" of="$KERN_DEV" bs=512; then
				umount /mnt/target 2>/dev/null
				_t64_ext4_die "Tomato64: failed writing kernel to $KERN_DEV - rebooting"
			fi
			if ! dd if=/dev/zero of="$KERN_DEV" bs=512 seek="$kern_blocks" count=8 2>/dev/null; then
				umount /mnt/target 2>/dev/null
				_t64_ext4_die "Tomato64: failed zero-padding $KERN_DEV - rebooting"
			fi
			;;
		ext4_copy)
			local src_kern="/mnt/target${KERN_FILE}"
			[ -f "$src_kern" ] || {
				umount /mnt/target 2>/dev/null
				_t64_ext4_die "Tomato64: missing extracted kernel $src_kern - rebooting"
			}
			mkdir -p /mnt/boot_tgt
			if ! mount -t ext4 "$KERN_DEV" /mnt/boot_tgt; then
				rmdir /mnt/boot_tgt 2>/dev/null
				umount /mnt/target 2>/dev/null
				_t64_ext4_die "Tomato64: failed mounting $KERN_DEV - rebooting"
			fi
			if ! cp "$src_kern" "/mnt/boot_tgt/${KERN_DEST_NAME}"; then
				umount /mnt/boot_tgt 2>/dev/null
				rmdir /mnt/boot_tgt 2>/dev/null
				umount /mnt/target 2>/dev/null
				_t64_ext4_die "Tomato64: failed copying kernel to $KERN_DEV - rebooting"
			fi
			sync
			if ! umount /mnt/boot_tgt 2>/dev/null; then
				sleep 1
				umount /mnt/boot_tgt 2>/dev/null || echo "Tomato64: WARNING: failed to unmount $KERN_DEV from /mnt/boot_tgt"
			fi
			rmdir /mnt/boot_tgt 2>/dev/null
			;;
		vfat_dir)
			mkdir -p /mnt/boot_tgt
			if ! mount -t vfat "$KERN_DEV" /mnt/boot_tgt; then
				rmdir /mnt/boot_tgt 2>/dev/null
				umount /mnt/target 2>/dev/null
				_t64_ext4_die "Tomato64: failed mounting vfat $KERN_DEV - rebooting"
			fi
			if ! cp -rL /mnt/target/boot/* /mnt/boot_tgt/; then
				umount /mnt/boot_tgt 2>/dev/null
				rmdir /mnt/boot_tgt 2>/dev/null
				umount /mnt/target 2>/dev/null
				_t64_ext4_die "Tomato64: failed copying /boot/* to $KERN_DEV - rebooting"
			fi
			sync
			if ! umount /mnt/boot_tgt 2>/dev/null; then
				sleep 1
				umount /mnt/boot_tgt 2>/dev/null || echo "Tomato64: WARNING: failed to unmount $KERN_DEV from /mnt/boot_tgt"
			fi
			rmdir /mnt/boot_tgt 2>/dev/null
			;;
		in_root)
			if [ "$FASTREBOOT" = "1" ] && [ -f /mnt/target/boot/bzImage ] && command -v kexec >/dev/null 2>&1; then
				if kexec -l /mnt/target/boot/bzImage --reuse-cmdline; then
					touch /tmp/.t64_kexec_loaded
				fi
			fi
			;;
	esac

	sync
	i=0
	while [ "$i" -lt 5 ]; do
		umount /mnt/target 2>/dev/null && break
		sleep 1
		i=$((i + 1))
	done
	if [ -e "/sys/fs/ext4/$ROOT_BDEV" ]; then
		mount -o remount,ro /mnt/target 2>/dev/null
		sync
	fi
	rmdir /mnt/target 2>/dev/null

	i=0
	while [ -e "/sys/fs/ext4/$ROOT_BDEV" ] && [ "$i" -lt 10 ]; do
		sync
		sleep 1
		i=$((i + 1))
	done
	if [ -e "/sys/fs/ext4/$ROOT_BDEV" ]; then
		echo "Tomato64: WARNING: $ROOT_DEV still listed in /sys/fs/ext4 before reboot"
	else
		echo "Tomato64: $ROOT_DEV cleanly unmounted (0 remaining superblock references)"
	fi

	echo "image successfully flashed"
	_t64_reboot
}
