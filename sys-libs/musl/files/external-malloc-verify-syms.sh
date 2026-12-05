#!/bin/sh
# Verify symbol and TLS section hygiene for external-allocator-backed musl libc
# (mimalloc, hardened_malloc, or rpmalloc).
# Usage:
#   verify-syms.sh obj  <path/to/ext_malloc.o>
#   verify-syms.sh dso  <path/to/libc.so>
#   verify-syms.sh ar   <path/to/libc.a>

set -eu
export LC_ALL=C

NM="${NM:-nm}"
READELF="${READELF:-readelf}"

mode="${1:-}"
target="${2:-}"

if [ -z "$mode" ] || [ -z "$target" ]; then
	echo "usage: $0 <obj|dso|ar> <file>" >&2
	exit 2
fi

fail() {
	echo "ERROR [$target]: $*" >&2
	exit 1
}

ALLOWED_OBJ_SYMS='^(malloc|calloc|realloc|free|aligned_alloc|malloc_usable_size|__libc_malloc|__libc_malloc_impl|__libc_calloc|__libc_realloc|__libc_free|__malloc_donate|__malloc_atfork)$'
LEAK_RE='^(_?mi_|h_(malloc|calloc|realloc|free|aligned_alloc|posix_memalign|memalign|valloc|pvalloc|cfree|mallopt|mallinfo)|chacha_|fatal_error$|rp(malloc|calloc|realloc|free|zalloc|aligned_|memalign|posix_memalign|valloc|pvalloc)|_Z[nd][aw])'

case "$mode" in
obj)
	# 1. Must not carry any TLS sections (.tbss / .tdata)
	sections="$("$READELF" -SW "$target")" || fail "cannot read sections"
	tls_secs="$(printf '%s\n' "$sections" | awk '
		sub(/^[[:space:]]*\[[[:space:]]*[0-9]+\][[:space:]]*/, "") {
			if ($1 ~ /^\.(tbss|tdata)/ || $7 ~ /^[[:alpha:]]*T[[:alpha:]]*$/) print $1
		}')"
	[ -z "$tls_secs" ] || fail "unexpected TLS sections in object: $tls_secs"

	# 2. Must not define any global/weak symbol outside the exact 13 allowed hooks
	symbols="$("$NM" --defined-only -g "$target")" || fail "cannot read global symbols"
	extra="$(printf '%s\n' "$symbols" | awk -v re="$ALLOWED_OBJ_SYMS" 'NF == 3 && $3 !~ re { print $3 }')"
	[ -z "$extra" ] || fail "unexpected global/weak symbols in object: $extra"

	# 3. Must not mark any public libc UND reference as STV_HIDDEN
	#    (which would hide that symbol in libc.so's .dynsym when linked)
	elf_symbols="$("$READELF" -sW "$target")" || fail "cannot read ELF symbols"
	bad_und="$(printf '%s\n' "$elf_symbols" | awk '$7 == "UND" && $6 == "HIDDEN" && $8 !~ /^__/ { print $8 }')"
	[ -z "$bad_und" ] || fail "public UND symbols poisoned with HIDDEN visibility: $bad_und"

	# 4. Verify all required public and internal symbols are defined
	defined="$(printf '%s\n' "$symbols" | awk '{ print $3 }')"
	for sym in \
		malloc calloc realloc free aligned_alloc malloc_usable_size \
		__libc_malloc __libc_malloc_impl __libc_calloc __libc_realloc __libc_free \
		__malloc_donate __malloc_atfork
	do
		printf '%s\n' "$defined" | grep -qx "$sym" \
			|| fail "missing required symbol in object: $sym"
	done
	;;

dso)
	# 1. libc.so MUST NOT have a PT_TLS program header
	segments="$("$READELF" -lW "$target")" || fail "cannot read program headers"
	if printf '%s\n' "$segments" | awk '$1 == "TLS" { found=1 } END { exit !found }'; then
		fail "libc.so must not contain a PT_TLS segment"
	fi

	# 2. libc.so must not export any internal allocator dynamic symbols
	symbols="$("$NM" -D --defined-only "$target")" || fail "cannot read dynamic symbols"
	leaked="$(printf '%s\n' "$symbols" | awk -v re="$LEAK_RE" '$3 ~ re { print $3 }')"
	[ -z "$leaked" ] || fail "leaked external allocator dynamic symbols in libc.so: $leaked"

	# 3. Verify standard allocator and key libc exports are intact
	exported="$(printf '%s\n' "$symbols" | awk '{ print $3 }')"
	for sym in \
		malloc calloc realloc free aligned_alloc memalign posix_memalign \
		reallocarray malloc_usable_size \
		environ getauxval getrusage sysinfo prctl \
		mmap munmap mprotect mremap madvise getrandom sysconf write abort fputs \
		clock_gettime open read close sched_yield syscall snprintf strstr getrlimit
	do
		printf '%s\n' "$exported" | grep -qx "$sym" \
			|| fail "missing required dynamic symbol in libc.so: $sym"
	done
	;;

ar)
	# libc.a must not leak any internal allocator global/weak symbols
	symbols="$("$NM" --defined-only -g "$target")" || fail "cannot read archive symbols"
	leaked="$(printf '%s\n' "$symbols" | awk -v re="$LEAK_RE" '$3 ~ re { print $3 }')"
	[ -z "$leaked" ] || fail "leaked external allocator symbols in libc.a: $leaked"
	;;

*)
	fail "unknown mode: $mode"
	;;
esac
