/*
 * Apple File Conduit (AFC / AFC2) server for HakiOS.
 * Serves /private/var/mobile/Media (com.apple.afc) and / (com.apple.afc2) over TCP.
 */
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "usbmux_proto.h"

#define AFC_MAGIC                     0x4141504c36414643ULL /* "CFA6LPAA" */

#define AFC_OP_STATUS                 0x00000001ULL
#define AFC_OP_DATA                   0x00000002ULL
#define AFC_OP_READ_DIR               0x00000003ULL
#define AFC_OP_REMOVE_PATH            0x00000008ULL
#define AFC_OP_MAKE_DIR               0x00000009ULL
#define AFC_OP_GET_FILE_INFO          0x0000000aULL
#define AFC_OP_GET_DEVINFO            0x0000000bULL
#define AFC_OP_FILE_OPEN              0x0000000dULL
#define AFC_OP_FILE_OPEN_RES          0x0000000eULL
#define AFC_OP_FILE_READ              0x0000000fULL
#define AFC_OP_FILE_WRITE             0x00000010ULL
#define AFC_OP_FILE_SEEK              0x00000011ULL
#define AFC_OP_FILE_TELL              0x00000012ULL
#define AFC_OP_FILE_TELL_RES          0x00000013ULL
#define AFC_OP_FILE_CLOSE             0x00000014ULL
#define AFC_OP_FILE_SET_SIZE          0x00000015ULL
#define AFC_OP_RENAME_PATH            0x00000018ULL
#define AFC_OP_FILE_LOCK              0x0000001bULL
#define AFC_OP_MAKE_LINK              0x0000001cULL
#define AFC_OP_SET_FILE_TIME          0x0000001eULL
#define AFC_OP_REMOVE_PATH_AND_CONT   0x00000022ULL

#define AFC_E_SUCCESS                 0ULL
#define AFC_E_UNKNOWN_ERROR           1ULL
#define AFC_E_OP_HEADER_INVALID       2ULL
#define AFC_E_NO_RESOURCES            3ULL
#define AFC_E_READ_ERROR              4ULL
#define AFC_E_WRITE_ERROR             5ULL
#define AFC_E_UNKNOWN_PACKET_TYPE     6ULL
#define AFC_E_INVALID_ARG             7ULL
#define AFC_E_OBJECT_NOT_FOUND        8ULL
#define AFC_E_OBJECT_IS_DIR           9ULL
#define AFC_E_PERM_DENIED             10ULL
#define AFC_E_OBJECT_EXISTS           12ULL
#define AFC_E_OP_NOT_SUPPORTED        15ULL
#define AFC_E_DIR_NOT_EMPTY           22ULL

#define AFC_MAX_HANDLES               64
#define AFC_MAX_PAYLOAD               (4u * 1024u * 1024u)

struct afc_hdr {
	uint64_t magic;
	uint64_t entire_length;
	uint64_t this_length;
	uint64_t packet_num;
	uint64_t operation;
} __attribute__((packed));

static bool
read_exact(int fd, void *buf, size_t n)
{
	uint8_t *p = buf;
	size_t off = 0;

	while (off < n) {
		ssize_t r = recv(fd, p + off, n - off, 0);
		if (r <= 0) {
			if (r < 0 && errno == EINTR) {
				continue;
			}
			return false;
		}
		off += (size_t)r;
	}
	return true;
}

static bool
write_exact(int fd, const void *buf, size_t n)
{
	const uint8_t *p = buf;
	size_t off = 0;

	while (off < n) {
		ssize_t w = send(fd, p + off, n - off, MSG_NOSIGNAL);
		if (w <= 0) {
			if (w < 0 && errno == EINTR) {
				continue;
			}
			return false;
		}
		off += (size_t)w;
	}
	return true;
}

static uint64_t
errno_to_afc(int e)
{
	switch (e) {
	case 0: return AFC_E_SUCCESS;
	case ENOENT: return AFC_E_OBJECT_NOT_FOUND;
	case EEXIST: return AFC_E_OBJECT_EXISTS;
	case EISDIR: return AFC_E_OBJECT_IS_DIR;
	case EACCES:
	case EPERM: return AFC_E_PERM_DENIED;
	case ENOTEMPTY: return AFC_E_DIR_NOT_EMPTY;
	case EINVAL: return AFC_E_INVALID_ARG;
	default: return AFC_E_UNKNOWN_ERROR;
	}
}

static bool
send_afc_packet(int fd, uint64_t pkt_num, uint64_t op, const void *hdr_data, size_t hdr_len,
    const void *payload, size_t payload_len)
{
	struct afc_hdr h;

	h.magic = AFC_MAGIC;
	h.this_length = sizeof(h) + hdr_len;
	h.entire_length = sizeof(h) + hdr_len + payload_len;
	h.packet_num = pkt_num;
	h.operation = op;
	if (!write_exact(fd, &h, sizeof(h))) {
		return false;
	}
	if (hdr_len > 0 && !write_exact(fd, hdr_data, hdr_len)) {
		return false;
	}
	if (payload_len > 0 && !write_exact(fd, payload, payload_len)) {
		return false;
	}
	return true;
}

static bool
send_afc_status(int fd, uint64_t pkt_num, uint64_t code)
{
	return send_afc_packet(fd, pkt_num, AFC_OP_STATUS, &code, sizeof(code), NULL, 0);
}

/* Resolve an AFC relative path safely inside root_dir. */
static bool
resolve_path(const char *root_dir, const char *rel, char *out, size_t out_sz)
{
	char clean[PATH_MAX];
	size_t cpos = 0;

	if (rel == NULL) {
		rel = "";
	}
	const char *p = rel;
	while (*p != 0) {
		while (*p == '/') {
			p++;
		}
		if (*p == 0) {
			break;
		}
		const char *seg = p;
		while (*p != 0 && *p != '/') {
			p++;
		}
		size_t slen = (size_t)(p - seg);
		if (slen == 1 && seg[0] == '.') {
			continue;
		}
		if (slen == 2 && seg[0] == '.' && seg[1] == '.') {
			while (cpos > 0 && clean[cpos - 1] != '/') {
				cpos--;
			}
			if (cpos > 0) {
				cpos--;
			}
			continue;
		}
		if (cpos + 1 + slen >= sizeof(clean)) {
			return false;
		}
		clean[cpos++] = '/';
		memcpy(clean + cpos, seg, slen);
		cpos += slen;
	}
	clean[cpos] = 0;

	if (strcmp(root_dir, "/") == 0) {
		snprintf(out, out_sz, "%s", cpos > 0 ? clean : "/");
	} else {
		snprintf(out, out_sz, "%s%s", root_dir, clean);
	}
	return true;
}

static int
remove_recursive(const char *path)
{
	struct stat st;
	if (lstat(path, &st) < 0) {
		return -1;
	}
	if (S_ISDIR(st.st_mode)) {
		DIR *d = opendir(path);
		if (d == NULL) {
			return -1;
		}
		struct dirent *de;
		while ((de = readdir(d)) != NULL) {
			if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
				continue;
			}
			char child[PATH_MAX];
			snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
			(void)remove_recursive(child);
		}
		closedir(d);
		return rmdir(path);
	}
	return unlink(path);
}

static void
kv_append(char *buf, size_t *pos, size_t cap, const char *k, const char *v)
{
	size_t kl = strlen(k) + 1, vl = strlen(v) + 1;
	if (*pos + kl + vl <= cap) {
		memcpy(buf + *pos, k, kl);
		*pos += kl;
		memcpy(buf + *pos, v, vl);
		*pos += vl;
	}
}

void
afc_serve_client(int fd, const char *root_dir)
{
	int handles[AFC_MAX_HANDLES];
	for (int i = 0; i < AFC_MAX_HANDLES; i++) {
		handles[i] = -1;
	}

	for (;;) {
		struct afc_hdr h;
		if (!read_exact(fd, &h, sizeof(h))) {
			break;
		}
		if (h.magic != AFC_MAGIC || h.this_length < sizeof(h) || h.entire_length < h.this_length) {
			break;
		}
		size_t hlen = (size_t)(h.this_length - sizeof(h));
		size_t plen = (size_t)(h.entire_length - h.this_length);
		if (hlen > AFC_MAX_PAYLOAD || plen > AFC_MAX_PAYLOAD) {
			send_afc_status(fd, h.packet_num, AFC_E_NO_RESOURCES);
			break;
		}
		uint8_t *hbuf = hlen > 0 ? malloc(hlen + 1) : NULL;
		uint8_t *pbuf = plen > 0 ? malloc(plen) : NULL;
		if ((hlen > 0 && hbuf == NULL) || (plen > 0 && pbuf == NULL)) {
			free(hbuf);
			free(pbuf);
			send_afc_status(fd, h.packet_num, AFC_E_NO_RESOURCES);
			break;
		}
		if ((hlen > 0 && !read_exact(fd, hbuf, hlen)) || (plen > 0 && !read_exact(fd, pbuf, plen))) {
			free(hbuf);
			free(pbuf);
			break;
		}
		if (hbuf != NULL) {
			hbuf[hlen] = 0;
		}

		bool ok = true;
		switch (h.operation) {
		case AFC_OP_GET_DEVINFO: {
			struct statfs sfs;
			memset(&sfs, 0, sizeof(sfs));
			(void)statfs(root_dir, &sfs);
			uint64_t bsize = sfs.f_bsize ? (uint64_t)sfs.f_bsize : 4096ULL;
			uint64_t total = (uint64_t)sfs.f_blocks * bsize;
			uint64_t avail = (uint64_t)sfs.f_bavail * bsize;
			char out[512], num[64];
			size_t pos = 0;
			kv_append(out, &pos, sizeof(out), "Model", "iPhone10,3");
			snprintf(num, sizeof(num), "%llu", (unsigned long long)total);
			kv_append(out, &pos, sizeof(out), "FSTotalBytes", num);
			snprintf(num, sizeof(num), "%llu", (unsigned long long)avail);
			kv_append(out, &pos, sizeof(out), "FSFreeBytes", num);
			snprintf(num, sizeof(num), "%llu", (unsigned long long)bsize);
			kv_append(out, &pos, sizeof(out), "FSBlockSize", num);
			ok = send_afc_packet(fd, h.packet_num, AFC_OP_DATA, NULL, 0, out, pos);
			break;
		}
		case AFC_OP_READ_DIR: {
			char full[PATH_MAX];
			if (!resolve_path(root_dir, (const char *)hbuf, full, sizeof(full))) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			DIR *d = opendir(full);
			if (d == NULL) {
				ok = send_afc_status(fd, h.packet_num, errno_to_afc(errno));
				break;
			}
			size_t cap = 4096, pos = 0;
			char *out = malloc(cap);
			struct dirent *de;
			while (out != NULL && (de = readdir(d)) != NULL) {
				size_t nl = strlen(de->d_name) + 1;
				if (pos + nl > cap) {
					cap *= 2;
					char *n = realloc(out, cap);
					if (n == NULL) {
						free(out);
						out = NULL;
						break;
					}
					out = n;
				}
				memcpy(out + pos, de->d_name, nl);
				pos += nl;
			}
			closedir(d);
			if (out == NULL) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_NO_RESOURCES);
			} else {
				ok = send_afc_packet(fd, h.packet_num, AFC_OP_DATA, NULL, 0, out, pos);
				free(out);
			}
			break;
		}
		case AFC_OP_GET_FILE_INFO: {
			char full[PATH_MAX];
			struct stat st;
			if (!resolve_path(root_dir, (const char *)hbuf, full, sizeof(full))) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			if (lstat(full, &st) < 0) {
				ok = send_afc_status(fd, h.packet_num, errno_to_afc(errno));
				break;
			}
			char out[1024], num[64];
			size_t pos = 0;
			snprintf(num, sizeof(num), "%llu", (unsigned long long)st.st_size);
			kv_append(out, &pos, sizeof(out), "st_size", num);
			snprintf(num, sizeof(num), "%llu", (unsigned long long)st.st_blocks);
			kv_append(out, &pos, sizeof(out), "st_blocks", num);
			snprintf(num, sizeof(num), "%u", (unsigned)st.st_nlink);
			kv_append(out, &pos, sizeof(out), "st_nlink", num);
			const char *ifmt = S_ISDIR(st.st_mode) ? "S_IFDIR" :
			    S_ISLNK(st.st_mode) ? "S_IFLNK" : "S_IFREG";
			kv_append(out, &pos, sizeof(out), "st_ifmt", ifmt);
			uint64_t mtime_ns = (uint64_t)st.st_mtimespec.tv_sec * 1000000000ULL + (uint64_t)st.st_mtimespec.tv_nsec;
			uint64_t btime_ns = (uint64_t)st.st_birthtimespec.tv_sec * 1000000000ULL + (uint64_t)st.st_birthtimespec.tv_nsec;
			snprintf(num, sizeof(num), "%llu", (unsigned long long)mtime_ns);
			kv_append(out, &pos, sizeof(out), "st_mtime", num);
			snprintf(num, sizeof(num), "%llu", (unsigned long long)(btime_ns ? btime_ns : mtime_ns));
			kv_append(out, &pos, sizeof(out), "st_birthtime", num);
			if (S_ISLNK(st.st_mode)) {
				char target[PATH_MAX];
				ssize_t tl = readlink(full, target, sizeof(target) - 1);
				if (tl >= 0) {
					target[tl] = 0;
					kv_append(out, &pos, sizeof(out), "LinkTarget", target);
				}
			}
			ok = send_afc_packet(fd, h.packet_num, AFC_OP_DATA, NULL, 0, out, pos);
			break;
		}
		case AFC_OP_MAKE_DIR: {
			char full[PATH_MAX];
			if (!resolve_path(root_dir, (const char *)hbuf, full, sizeof(full))) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			int r = mkdir(full, 0755);
			ok = send_afc_status(fd, h.packet_num, (r == 0 || errno == EEXIST) ? AFC_E_SUCCESS : errno_to_afc(errno));
			break;
		}
		case AFC_OP_REMOVE_PATH: {
			char full[PATH_MAX];
			if (!resolve_path(root_dir, (const char *)hbuf, full, sizeof(full))) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			struct stat st;
			int r = lstat(full, &st);
			if (r == 0) {
				r = S_ISDIR(st.st_mode) ? rmdir(full) : unlink(full);
			}
			ok = send_afc_status(fd, h.packet_num, r == 0 ? AFC_E_SUCCESS : errno_to_afc(errno));
			break;
		}
		case AFC_OP_REMOVE_PATH_AND_CONT: {
			char full[PATH_MAX];
			if (!resolve_path(root_dir, (const char *)hbuf, full, sizeof(full))) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			int r = remove_recursive(full);
			ok = send_afc_status(fd, h.packet_num, r == 0 ? AFC_E_SUCCESS : errno_to_afc(errno));
			break;
		}
		case AFC_OP_RENAME_PATH: {
			const char *from_rel = (const char *)hbuf;
			size_t fl = from_rel ? strlen(from_rel) : 0;
			const char *to_rel = (hbuf != NULL && fl + 1 < hlen) ? (const char *)(hbuf + fl + 1) : NULL;
			char from_full[PATH_MAX], to_full[PATH_MAX];
			if (to_rel == NULL || !resolve_path(root_dir, from_rel, from_full, sizeof(from_full)) ||
			    !resolve_path(root_dir, to_rel, to_full, sizeof(to_full))) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			int r = rename(from_full, to_full);
			ok = send_afc_status(fd, h.packet_num, r == 0 ? AFC_E_SUCCESS : errno_to_afc(errno));
			break;
		}
		case AFC_OP_FILE_OPEN: {
			if (hlen < 9) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			uint64_t mode = 0;
			memcpy(&mode, hbuf, 8);
			const char *rel = (const char *)(hbuf + 8);
			char full[PATH_MAX];
			if (!resolve_path(root_dir, rel, full, sizeof(full))) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			int oflags = O_RDONLY;
			switch (mode) {
			case 1: oflags = O_RDONLY; break;
			case 2: oflags = O_RDWR; break;
			case 3: oflags = O_WRONLY | O_CREAT | O_TRUNC; break;
			case 4: oflags = O_RDWR | O_CREAT | O_TRUNC; break;
			case 5: oflags = O_WRONLY | O_CREAT | O_APPEND; break;
			case 6: oflags = O_RDWR | O_CREAT | O_APPEND; break;
			default: oflags = O_RDONLY; break;
			}
			int slot = -1;
			for (int i = 1; i < AFC_MAX_HANDLES; i++) {
				if (handles[i] < 0) {
					slot = i;
					break;
				}
			}
			if (slot < 0) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_NO_RESOURCES);
				break;
			}
			int f = open(full, oflags, 0644);
			if (f < 0) {
				ok = send_afc_status(fd, h.packet_num, errno_to_afc(errno));
				break;
			}
			if (mode >= 3) {
				fprintf(stderr, "usbmuxd: afc open-write %s\n", full);
			}
			handles[slot] = f;
			uint64_t handle = (uint64_t)slot;
			ok = send_afc_packet(fd, h.packet_num, AFC_OP_FILE_OPEN_RES, &handle, sizeof(handle), NULL, 0);
			break;
		}
		case AFC_OP_FILE_READ: {
			if (hlen < 16) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			uint64_t handle = 0, req_len = 0;
			memcpy(&handle, hbuf, 8);
			memcpy(&req_len, hbuf + 8, 8);
			if (handle == 0 || handle >= AFC_MAX_HANDLES || handles[handle] < 0) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			if (req_len > 1024 * 1024) {
				req_len = 1024 * 1024;
			}
			uint8_t *rbuf = req_len > 0 ? malloc((size_t)req_len) : NULL;
			ssize_t got = req_len > 0 ? read(handles[handle], rbuf, (size_t)req_len) : 0;
			if (got < 0) {
				free(rbuf);
				ok = send_afc_status(fd, h.packet_num, AFC_E_READ_ERROR);
			} else {
				ok = send_afc_packet(fd, h.packet_num, AFC_OP_DATA, NULL, 0, rbuf, (size_t)got);
				free(rbuf);
			}
			break;
		}
		case AFC_OP_FILE_WRITE: {
			if (hlen < 8) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			uint64_t handle = 0;
			memcpy(&handle, hbuf, 8);
			if (handle == 0 || handle >= AFC_MAX_HANDLES || handles[handle] < 0) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			size_t off = 0;
			bool werr = false;
			while (off < plen) {
				ssize_t w = write(handles[handle], pbuf + off, plen - off);
				if (w < 0) {
					if (errno == EINTR) {
						continue;
					}
					werr = true;
					break;
				}
				off += (size_t)w;
			}
			ok = send_afc_status(fd, h.packet_num, werr ? AFC_E_WRITE_ERROR : AFC_E_SUCCESS);
			break;
		}
		case AFC_OP_FILE_SEEK: {
			if (hlen < 24) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			uint64_t handle = 0, whence = 0;
			int64_t offset = 0;
			memcpy(&handle, hbuf, 8);
			memcpy(&whence, hbuf + 8, 8);
			memcpy(&offset, hbuf + 16, 8);
			if (handle == 0 || handle >= AFC_MAX_HANDLES || handles[handle] < 0) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			int wh = whence == 0 ? SEEK_SET : whence == 1 ? SEEK_CUR : SEEK_END;
			off_t r = lseek(handles[handle], (off_t)offset, wh);
			ok = send_afc_status(fd, h.packet_num, r < 0 ? errno_to_afc(errno) : AFC_E_SUCCESS);
			break;
		}
		case AFC_OP_FILE_TELL: {
			if (hlen < 8) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			uint64_t handle = 0;
			memcpy(&handle, hbuf, 8);
			if (handle == 0 || handle >= AFC_MAX_HANDLES || handles[handle] < 0) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			off_t pos = lseek(handles[handle], 0, SEEK_CUR);
			if (pos < 0) {
				ok = send_afc_status(fd, h.packet_num, errno_to_afc(errno));
			} else {
				uint64_t u = (uint64_t)pos;
				ok = send_afc_packet(fd, h.packet_num, AFC_OP_FILE_TELL_RES, &u, sizeof(u), NULL, 0);
			}
			break;
		}
		case AFC_OP_FILE_CLOSE: {
			if (hlen < 8) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			uint64_t handle = 0;
			memcpy(&handle, hbuf, 8);
			if (handle > 0 && handle < AFC_MAX_HANDLES && handles[handle] >= 0) {
				close(handles[handle]);
				handles[handle] = -1;
			}
			ok = send_afc_status(fd, h.packet_num, AFC_E_SUCCESS);
			break;
		}
		case AFC_OP_FILE_SET_SIZE: {
			if (hlen < 16) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			uint64_t handle = 0, new_size = 0;
			memcpy(&handle, hbuf, 8);
			memcpy(&new_size, hbuf + 8, 8);
			if (handle == 0 || handle >= AFC_MAX_HANDLES || handles[handle] < 0) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			int r = ftruncate(handles[handle], (off_t)new_size);
			ok = send_afc_status(fd, h.packet_num, r == 0 ? AFC_E_SUCCESS : errno_to_afc(errno));
			break;
		}
		case AFC_OP_FILE_LOCK:
			ok = send_afc_status(fd, h.packet_num, AFC_E_SUCCESS);
			break;
		case AFC_OP_SET_FILE_TIME: {
			if (hlen < 9) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			uint64_t ns = 0;
			memcpy(&ns, hbuf, 8);
			char full[PATH_MAX];
			if (!resolve_path(root_dir, (const char *)(hbuf + 8), full, sizeof(full))) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			struct timeval tv[2];
			tv[0].tv_sec = tv[1].tv_sec = (long)(ns / 1000000000ULL);
			tv[0].tv_usec = tv[1].tv_usec = (int)((ns % 1000000000ULL) / 1000ULL);
			int r = utimes(full, tv);
			ok = send_afc_status(fd, h.packet_num, r == 0 ? AFC_E_SUCCESS : errno_to_afc(errno));
			break;
		}
		case AFC_OP_MAKE_LINK: {
			if (hlen < 10) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			uint64_t ltype = 0;
			memcpy(&ltype, hbuf, 8);
			const char *target = (const char *)(hbuf + 8);
			size_t tl = strlen(target);
			const char *link_rel = (8 + tl + 1 < hlen) ? (const char *)(hbuf + 8 + tl + 1) : NULL;
			char link_full[PATH_MAX], target_full[PATH_MAX];
			if (link_rel == NULL || !resolve_path(root_dir, link_rel, link_full, sizeof(link_full))) {
				ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				break;
			}
			int r;
			if (ltype == 1) {
				if (!resolve_path(root_dir, target, target_full, sizeof(target_full))) {
					ok = send_afc_status(fd, h.packet_num, AFC_E_INVALID_ARG);
					break;
				}
				r = link(target_full, link_full);
			} else {
				r = symlink(target, link_full);
			}
			ok = send_afc_status(fd, h.packet_num, r == 0 ? AFC_E_SUCCESS : errno_to_afc(errno));
			break;
		}
		default:
			ok = send_afc_status(fd, h.packet_num, AFC_E_OP_NOT_SUPPORTED);
			break;
		}
		free(hbuf);
		free(pbuf);
		if (!ok) {
			break;
		}
	}

	for (int i = 0; i < AFC_MAX_HANDLES; i++) {
		if (handles[i] >= 0) {
			close(handles[i]);
		}
	}
	close(fd);
}

struct afc_listen_arg {
	int  lfd;
	char root_dir[PATH_MAX];
};

static void *
afc_accept_thread(void *arg)
{
	struct afc_listen_arg *a = arg;
	int cfd = accept(a->lfd, NULL, NULL);
	close(a->lfd);
	if (cfd >= 0) {
		int one = 1;
		(void)setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		afc_serve_client(cfd, a->root_dir);
	}
	free(a);
	return NULL;
}

uint16_t
start_afc_listener(const char *root_dir)
{
	int lfd = socket(AF_INET, SOCK_STREAM, 0);
	if (lfd < 0) {
		return 0;
	}
	int one = 1;
	(void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sa.sin_port = 0;
	if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(lfd, 4) < 0) {
		close(lfd);
		return 0;
	}
	socklen_t slen = sizeof(sa);
	if (getsockname(lfd, (struct sockaddr *)&sa, &slen) < 0) {
		close(lfd);
		return 0;
	}
	struct afc_listen_arg *a = malloc(sizeof(*a));
	if (a == NULL) {
		close(lfd);
		return 0;
	}
	a->lfd = lfd;
	strlcpy(a->root_dir, root_dir, sizeof(a->root_dir));
	pthread_t th;
	if (pthread_create(&th, NULL, afc_accept_thread, a) != 0) {
		close(lfd);
		free(a);
		return 0;
	}
	pthread_detach(th);
	return ntohs(sa.sin_port);
}
