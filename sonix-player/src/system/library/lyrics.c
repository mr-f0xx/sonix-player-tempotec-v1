#include "lyrics.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/system/library/metadata.h"

#define LYRICS_FILE_MAX (256 * 1024)
#define LYRICS_LINES_MAX 4000

// ---------------------------------------------------------------------------
// The text, as UTF-8
// ---------------------------------------------------------------------------

static bool valid_utf8(const unsigned char *p, size_t len) {
	size_t i = 0;
	while (i < len) {
		unsigned char c = p[i];
		size_t follow;
		if (c < 0x80) {
			follow = 0;
		} else if ((c & 0xE0) == 0xC0) {
			follow = 1;
		} else if ((c & 0xF0) == 0xE0) {
			follow = 2;
		} else if ((c & 0xF8) == 0xF0) {
			follow = 3;
		} else {
			return false;
		}
		if (i + follow >= len && follow) {
			return false;
		}
		for (size_t k = 1; k <= follow; k++) {
			if ((p[i + k] & 0xC0) != 0x80) {
				return false;
			}
		}
		i += follow + 1;
	}
	return true;
}

static size_t put_utf8(char *out, uint32_t cp) {
	if (cp < 0x80) {
		out[0] = (char)cp;
		return 1;
	}
	if (cp < 0x800) {
		out[0] = (char)(0xC0 | (cp >> 6));
		out[1] = (char)(0x80 | (cp & 0x3F));
		return 2;
	}
	if (cp < 0x10000) {
		out[0] = (char)(0xE0 | (cp >> 12));
		out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
		out[2] = (char)(0x80 | (cp & 0x3F));
		return 3;
	}
	out[0] = (char)(0xF0 | (cp >> 18));
	out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
	out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
	out[3] = (char)(0x80 | (cp & 0x3F));
	return 4;
}

// A malloc'd, NUL-terminated UTF-8 copy of what a file holds.
static char *to_utf8(const unsigned char *data, size_t len) {
	if (len >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) {
		data += 3;
		len -= 3;
	}

	if (len >= 2 && ((data[0] == 0xFF && data[1] == 0xFE) || (data[0] == 0xFE && data[1] == 0xFF))) {
		bool big = data[0] == 0xFE;
		char *out = malloc(len * 2 + 1);
		if (!out) {
			return NULL;
		}
		size_t o = 0;
		for (size_t i = 2; i + 1 < len; i += 2) {
			uint32_t u = big ? ((uint32_t)data[i] << 8 | data[i + 1]) : ((uint32_t)data[i + 1] << 8 | data[i]);
			if (u >= 0xD800 && u < 0xDC00 && i + 3 < len) {
				uint32_t lo = big ? ((uint32_t)data[i + 2] << 8 | data[i + 3]) : ((uint32_t)data[i + 3] << 8 | data[i + 2]);
				if (lo >= 0xDC00 && lo < 0xE000) {
					u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
					i += 2;
				}
			}
			if (u == 0) {
				break;
			}
			o += put_utf8(out + o, u);
		}
		out[o] = '\0';
		return out;
	}

	if (valid_utf8(data, len)) {
		char *out = malloc(len + 1);
		if (out) {
			memcpy(out, data, len);
			out[len] = '\0';
		}
		return out;
	}

	// Neither: Latin-1, which is what a desktop that is not asked writes.
	char *out = malloc(len * 2 + 1);
	if (!out) {
		return NULL;
	}
	size_t o = 0;
	for (size_t i = 0; i < len; i++) {
		o += put_utf8(out + o, data[i]);
	}
	out[o] = '\0';
	return out;
}

static char *read_text_file(const char *path) {
	FILE *f = fopen(path, "rb");
	if (!f) {
		return NULL;
	}
	unsigned char *buf = malloc(LYRICS_FILE_MAX);
	size_t len = buf ? fread(buf, 1, LYRICS_FILE_MAX, f) : 0;
	fclose(f);
	char *text = len > 0 ? to_utf8(buf, len) : NULL;
	free(buf);
	return text;
}

// ---------------------------------------------------------------------------
// Where the text comes from
// ---------------------------------------------------------------------------

// "<dir>/<name>.<ext>", with a name that cannot hold a slash.
static char *read_beside(const char *path, const char *name, size_t name_len, const char *ext) {
	if (name_len == 0 || memchr(name, '/', name_len)) {
		return NULL;
	}
	const char *slash = strrchr(path, '/');
	size_t dir_len = slash ? (size_t)(slash - path) : 0;
	char candidate[1024];
	int n = snprintf(candidate, sizeof(candidate), "%.*s%s%.*s.%s", (int)dir_len, path, slash ? "/" : "", (int)name_len,
					 name, ext);
	if (n <= 0 || (size_t)n >= sizeof(candidate)) {
		return NULL;
	}
	return read_text_file(candidate);
}

static char *read_by_names(const char *path, const char *title, const char *ext) {
	const char *slash = strrchr(path, '/');
	const char *base = slash ? slash + 1 : path;
	const char *dot = strrchr(base, '.');
	size_t base_len = dot && dot != base ? (size_t)(dot - base) : strlen(base);

	char *text = read_beside(path, base, base_len, ext);
	if (!text && title && title[0]) {
		text = read_beside(path, title, strlen(title), ext);
	}
	return text;
}

// ---------------------------------------------------------------------------
// LRC
// ---------------------------------------------------------------------------

// "mm:ss", "mm:ss.xx", "mm:ss.xxx" or "mm:ss:xx", in milliseconds.
static bool parse_time(const char *t, size_t n, int32_t *ms) {
	size_t i = 0;
	long minutes = 0;
	if (i >= n || !isdigit((unsigned char)t[i])) {
		return false;
	}
	while (i < n && isdigit((unsigned char)t[i])) {
		minutes = minutes * 10 + (t[i++] - '0');
	}
	if (i >= n || t[i++] != ':' || i >= n || !isdigit((unsigned char)t[i])) {
		return false;
	}
	long seconds = 0;
	while (i < n && isdigit((unsigned char)t[i])) {
		seconds = seconds * 10 + (t[i++] - '0');
	}
	long fraction = 0;
	if (i < n && (t[i] == '.' || t[i] == ':')) {
		i++;
		long scale = 100;
		while (i < n && isdigit((unsigned char)t[i])) {
			fraction += (t[i++] - '0') * scale;
			scale /= 10;
		}
	}
	if (i != n) {
		return false;
	}
	*ms = (int32_t)(minutes * 60000 + seconds * 1000 + fraction);
	return true;
}

static bool line_has_time(const char *line) {
	while (*line == ' ' || *line == '\t') {
		line++;
	}
	if (*line != '[') {
		return false;
	}
	const char *end = strchr(line, ']');
	int32_t ms;
	return end && parse_time(line + 1, (size_t)(end - line - 1), &ms);
}

// Word stamps from enhanced LRC ("<00:12.34>") taken out of the text, in place.
static void strip_word_stamps(char *text) {
	char *w = text;
	for (char *r = text; *r;) {
		if (*r == '<') {
			char *end = strchr(r, '>');
			int32_t ms;
			if (end && parse_time(r + 1, (size_t)(end - r - 1), &ms)) {
				r = end + 1;
				continue;
			}
		}
		*w++ = *r++;
	}
	*w = '\0';
}

static char *trim(char *s) {
	while (*s == ' ' || *s == '\t') {
		s++;
	}
	size_t n = strlen(s);
	while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) {
		s[--n] = '\0';
	}
	return s;
}

typedef struct {
	lyrics_line_t line;
	int order;
} sortable_t;

static int by_time(const void *a, const void *b) {
	const sortable_t *x = a, *y = b;
	if (x->line.ms != y->line.ms) {
		return x->line.ms < y->line.ms ? -1 : 1;
	}
	return x->order - y->order;
}

static bool add_line(sortable_t **lines, int *count, int *cap, int32_t ms, const char *text) {
	if (*count >= LYRICS_LINES_MAX) {
		return false;
	}
	if (*count == *cap) {
		int grown = *cap ? *cap * 2 : 64;
		sortable_t *bigger = realloc(*lines, (size_t)grown * sizeof(*bigger));
		if (!bigger) {
			return false;
		}
		*lines = bigger;
		*cap = grown;
	}
	(*lines)[*count].line.ms = ms;
	(*lines)[*count].line.text = text;
	(*lines)[*count].order = *count;
	(*count)++;
	return true;
}

// Splits `text` (kept as the arena) into lines.
static bool parse(char *text, lyrics_t *out) {
	bool synced = false;
	for (char *p = text; *p;) {
		char *nl = strchr(p, '\n');
		if (nl) {
			*nl = '\0';
		}
		if (!synced && line_has_time(p)) {
			synced = true;
		}
		if (nl) {
			*nl = '\n';
			p = nl + 1;
		} else {
			break;
		}
	}

	sortable_t *lines = NULL;
	int count = 0;
	int cap = 0;
	int32_t offset = 0;
	bool blank_pending = false;

	char *p = text;
	while (p && *p) {
		char *nl = strchr(p, '\n');
		if (nl) {
			*nl = '\0';
		}
		char *next = nl ? nl + 1 : NULL;
		char *line = trim(p);

		// The leading tags: times, the offset, and the header tags ([ar:] and
		// the like) that name the song rather than being part of it.
		int32_t times[16];
		int time_count = 0;
		bool header = false;
		while (*line == '[') {
			char *end = strchr(line, ']');
			if (!end) {
				break;
			}
			int32_t ms;
			if (parse_time(line + 1, (size_t)(end - line - 1), &ms)) {
				if (time_count < 16) {
					times[time_count++] = ms;
				}
			} else if (strncmp(line + 1, "offset:", 7) == 0) {
				offset = (int32_t)strtol(line + 8, NULL, 10);
				header = true;
			} else if (isalpha((unsigned char)line[1]) && memchr(line + 1, ':', (size_t)(end - line - 1))) {
				header = true;
			} else {
				break;
			}
			line = end + 1;
		}
		line = trim(line);
		strip_word_stamps(line);

		if (synced) {
			for (int i = 0; i < time_count; i++) {
				add_line(&lines, &count, &cap, times[i], line);
			}
		} else if (!header || line[0]) {
			// Untimed: kept as written, one empty line between verses at most,
			// none at the ends.
			if (!line[0]) {
				blank_pending = count > 0;
			} else {
				if (blank_pending) {
					add_line(&lines, &count, &cap, -1, "");
					blank_pending = false;
				}
				add_line(&lines, &count, &cap, -1, line);
			}
		}
		p = next;
	}

	if (count == 0) {
		free(lines);
		return false;
	}

	if (synced) {
		qsort(lines, (size_t)count, sizeof(*lines), by_time);
		for (int i = 0; i < count; i++) {
			lines[i].line.ms -= offset; // a positive offset shows the words sooner
			if (lines[i].line.ms < 0) {
				lines[i].line.ms = 0;
			}
		}
	}

	out->lines = count > 0 ? malloc((size_t)count * sizeof(*out->lines)) : NULL;
	if (!out->lines) {
		free(lines);
		return false;
	}
	for (int i = 0; i < count; i++) {
		out->lines[i] = lines[i].line;
	}
	free(lines);
	out->count = count;
	out->synced = synced;
	return true;
}

// ---------------------------------------------------------------------------

bool lyrics_from_text(const char *text, lyrics_t *out) {
	memset(out, 0, sizeof(*out));
	if (!text || !text[0]) {
		return false;
	}
	// The parser takes the arena over: it keeps line pointers into it.
	size_t len = strlen(text) + 1;
	out->arena = malloc(len);
	if (!out->arena) {
		return false;
	}
	memcpy(out->arena, text, len);
	if (!parse(out->arena, out)) {
		lyrics_free(out);
		return false;
	}
	return true;
}

bool lyrics_load(const char *path, const char *title, lyrics_t *out) {
	memset(out, 0, sizeof(*out));
	if (!path || !path[0]) {
		return false;
	}

	char *text = read_by_names(path, title, "lrc");
	if (!text) {
		text = metadata_read_lyrics(path);
		if (text) {
			// Tags are already UTF-8; only a stray BOM is taken off.
			if ((unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF) {
				memmove(text, text + 3, strlen(text + 3) + 1);
			}
		}
	}
	if (!text) {
		text = read_by_names(path, title, "txt");
	}
	if (!text) {
		return false;
	}

	out->arena = text;
	if (!parse(text, out)) {
		lyrics_free(out);
		return false;
	}
	return true;
}

// ---------------------------------------------------------------------------
// TTML (Apple Music catalog lyrics)
// ---------------------------------------------------------------------------

// "12.5s", "00:12.500" or "1:02:03.456" into milliseconds.
static bool ttml_time(const char *s, size_t n, int32_t *ms) {
	while (n && isspace((unsigned char)*s)) {
		s++;
		n--;
	}
	while (n && isspace((unsigned char)s[n - 1])) {
		n--;
	}
	if (n && (s[n - 1] == 's' || s[n - 1] == 'S')) {
		n--;
	}
	if (!n) {
		return false;
	}
	int colons = 0;
	for (size_t i = 0; i < n; i++) {
		if (s[i] == ':') {
			colons++;
		}
	}
	if (colons > 2) {
		return false;
	}
	const char *p = s;
	const char *end = s + n;
	int64_t total = 0;
	for (int idx = 0; idx <= colons; idx++) {
		const char *pe = idx < colons ? memchr(p, ':', (size_t)(end - p)) : end;
		if (!pe) {
			return false;
		}
		int64_t val = 0;
		bool any = false;
		while (p < pe && isdigit((unsigned char)*p)) {
			val = val * 10 + (*p - '0');
			p++;
			any = true;
		}
		if (!any) {
			return false;
		}
		int64_t frac_ms = 0;
		int scale = 100;
		if (p < pe && (*p == '.' || *p == ',')) {
			p++;
			while (p < pe && isdigit((unsigned char)*p)) {
				if (scale > 0) {
					frac_ms += (*p - '0') * scale;
					scale /= 10;
				}
				p++;
			}
		}
		if (p != pe) {
			return false;
		}
		if (idx < colons) {
			if (colons == 2 && idx == 0) {
				total += val * 3600000 + frac_ms * 3600;
			} else {
				total += val * 60000 + frac_ms * 60;
			}
			p = pe + 1;
		} else {
			total += val * 1000 + frac_ms;
		}
	}
	if (total < 0 || total > INT32_MAX) {
		return false;
	}
	*ms = (int32_t)total;
	return true;
}

// One XML entity at `s` (which points at '&'), decoded into `out` as UTF-8.
// Returns the bytes consumed including the ';', or 0 when it is not one.
static size_t ttml_entity(const char *s, const char *end, char *out, size_t *out_len) {
	const char *semi = memchr(s, ';', (size_t)(end - s));
	if (!semi || semi == s + 1) {
		return 0;
	}
	const char *name = s + 1;
	size_t n = (size_t)(semi - name);
	if (n == 3 && !memcmp(name, "amp", 3)) {
		out[(*out_len)++] = '&';
	} else if (n == 2 && !memcmp(name, "lt", 2)) {
		out[(*out_len)++] = '<';
	} else if (n == 2 && !memcmp(name, "gt", 2)) {
		out[(*out_len)++] = '>';
	} else if (n == 4 && !memcmp(name, "quot", 4)) {
		out[(*out_len)++] = '"';
	} else if (n == 4 && !memcmp(name, "apos", 4)) {
		out[(*out_len)++] = '\'';
	} else if (n == 4 && !memcmp(name, "nbsp", 4)) {
		out[(*out_len)++] = ' ';
	} else if (n >= 2 && name[0] == '#') {
		uint32_t cp = 0;
		bool ok = false;
		if (name[1] == 'x' || name[1] == 'X') {
			for (size_t i = 2; i < n; i++) {
				char c = name[i];
				uint32_t d;
				if (c >= '0' && c <= '9') {
					d = (uint32_t)(c - '0');
				} else if (c >= 'a' && c <= 'f') {
					d = (uint32_t)(c - 'a' + 10);
				} else if (c >= 'A' && c <= 'F') {
					d = (uint32_t)(c - 'A' + 10);
				} else {
					ok = false;
					break;
				}
				cp = cp * 16 + d;
				ok = true;
			}
		} else {
			for (size_t i = 1; i < n; i++) {
				if (!isdigit((unsigned char)name[i])) {
					ok = false;
					break;
				}
				cp = cp * 10 + (uint32_t)(name[i] - '0');
				ok = true;
			}
		}
		if (!ok || cp == 0 || cp > 0x10FFFF) {
			return 0;
		}
		*out_len += put_utf8(out + *out_len, cp);
	} else {
		return 0;
	}
	return (size_t)(semi - s) + 1;
}

// The local name of a tag (namespace prefix dropped) and whether it closes.
// Only the tag name is inspected, so colons inside attribute values (a
// timestamp, a URL) do not look like a prefix.
static const char *ttml_tag_name(const char *p, const char *gt, bool *closing) {
	const char *name = p + 1;
	if (name > gt) {
		name = gt;
	}
	bool close = false;
	if (name < gt && *name == '/') {
		close = true;
		name++;
	}
	if (closing) {
		*closing = close;
	}
	const char *name_end = name;
	while (name_end < gt && !isspace((unsigned char)*name_end) && *name_end != '/') {
		name_end++;
	}
	const char *colon = name_end > name ? memchr(name, ':', (size_t)(name_end - name)) : NULL;
	if (colon) {
		name = colon + 1;
	}
	return name;
}

// The text between a <p> and its closing tag: nested tags dropped, entities
// decoded, whitespace collapsed.
static char *ttml_text(const char *start, const char *end) {
	char *out = malloc((size_t)(end - start) + 1);
	if (!out) {
		return NULL;
	}
	size_t len = 0;
	bool pending_space = false;
	for (const char *p = start; p < end;) {
		if (*p == '<') {
			const char *gt = memchr(p, '>', (size_t)(end - p));
			if (!gt) {
				break;
			}
			const char *name = ttml_tag_name(p, gt, NULL);
			if (gt - name >= 2 && (name[0] == 'b' || name[0] == 'B') &&
				(name[1] == 'r' || name[1] == 'R')) {
				if (len > 0) {
					pending_space = true;
				}
			}
			p = gt + 1;
			continue;
		}
		if (*p == '&') {
			char ent[8];
			size_t elen = 0;
			size_t used = ttml_entity(p, end, ent, &elen);
			if (used) {
				for (size_t i = 0; i < elen; i++) {
					char c = ent[i];
					if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
						if (len > 0) {
							pending_space = true;
						}
					} else {
						if (pending_space) {
							out[len++] = ' ';
							pending_space = false;
						}
						out[len++] = c;
					}
				}
				p += used;
				continue;
			}
		}
		char c = *p++;
		if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
			if (len > 0) {
				pending_space = true;
			}
		} else {
			if (pending_space) {
				out[len++] = ' ';
				pending_space = false;
			}
			out[len++] = c;
		}
	}
	out[len] = '\0';
	return out;
}

static bool ttml_attr(const char *tag, const char *tag_end, const char *name, char *out,
					  size_t out_size) {
	size_t name_len = strlen(name);
	for (const char *p = tag; p < tag_end; p++) {
		if (p > tag && !isspace((unsigned char)p[-1])) {
			continue;
		}
		if ((size_t)(tag_end - p) <= name_len || memcmp(p, name, name_len) != 0) {
			continue;
		}
		const char *q = p + name_len;
		while (q < tag_end && isspace((unsigned char)*q)) {
			q++;
		}
		if (q >= tag_end || *q != '=') {
			continue;
		}
		q++;
		while (q < tag_end && isspace((unsigned char)*q)) {
			q++;
		}
		if (q >= tag_end || (*q != '"' && *q != '\'')) {
			continue;
		}
		char quote = *q++;
		const char *e = memchr(q, quote, (size_t)(tag_end - q));
		if (!e) {
			continue;
		}
		size_t n = (size_t)(e - q);
		if (n >= out_size) {
			n = out_size - 1;
		}
		memcpy(out, q, n);
		out[n] = '\0';
		return true;
	}
	return false;
}

// The closing </p> (namespace prefix allowed) at or after `start`.
static const char *ttml_close_p(const char *start) {
	for (const char *p = start; (p = strchr(p, '<')) != NULL; p++) {
		const char *gt = strchr(p, '>');
		if (!gt) {
			return NULL;
		}
		bool closing = false;
		const char *name = ttml_tag_name(p, gt, &closing);
		if (closing && gt - name >= 1 && (name[0] == 'p' || name[0] == 'P') &&
			(name + 1 == gt || isspace((unsigned char)name[1]))) {
			return p;
		}
	}
	return NULL;
}

// Apple's <audio lyricOffset="1.167"/> calibration: seconds every line's
// timestamp is late by, added to the parsed times. Zero when absent or
// unreadable.
static int32_t ttml_lyric_offset_ms(const char *ttml) {
	const char *p = ttml;
	while ((p = strstr(p, "lyricOffset")) != NULL) {
		const char *q = p + 11;
		while (*q && isspace((unsigned char)*q)) {
			q++;
		}
		if (*q == '=') {
			q++;
			while (*q && isspace((unsigned char)*q)) {
				q++;
			}
			if (*q == '"' || *q == '\'') {
				char quote = *q++;
				char *end = NULL;
				double secs = strtod(q, &end);
				if (end && end != q && (*end == quote || isspace((unsigned char)*end))) {
					double ms = secs * 1000.0;
					if (ms > 60000.0) {
						ms = 60000.0;
					} else if (ms < -60000.0) {
						ms = -60000.0;
					}
					return (int32_t)(ms >= 0 ? ms + 0.5 : ms - 0.5);
				}
			}
		}
		p += 11;
	}
	return 0;
}

bool lyrics_from_ttml(const char *ttml, lyrics_t *out) {
	memset(out, 0, sizeof(*out));
	if (!ttml || !ttml[0]) {
		return false;
	}
	sortable_t *lines = NULL;
	int count = 0;
	int cap = 0;
	bool synced = false;
	const char *p = ttml;
	while ((p = strchr(p, '<')) != NULL) {
		const char *tag_end = strchr(p, '>');
		if (!tag_end) {
			break;
		}
		bool closing = false;
		const char *name = ttml_tag_name(p, tag_end, &closing);
		if (closing) {
			p = tag_end + 1;
			continue;
		}
		if (!(tag_end - name >= 1 && (name[0] == 'p' || name[0] == 'P') &&
			  (name + 1 == tag_end || isspace((unsigned char)name[1]) || name[1] == '/'))) {
			p = tag_end + 1;
			continue;
		}
		bool self_closing = tag_end > p && tag_end[-1] == '/';
		const char *content = tag_end + 1;
		if (self_closing) {
			p = content;
			continue;
		}
		const char *close = ttml_close_p(content);
		const char *content_end = close ? close : content + strlen(content);
		char begin[64];
		int32_t ms = -1;
		bool has_begin = ttml_attr(p, tag_end, "begin", begin, sizeof(begin)) &&
						 ttml_time(begin, strlen(begin), &ms);
		if (has_begin) {
			synced = true;
		}
		char *text = ttml_text(content, content_end);
		if (!text) {
			break;
		}
		if (text[0]) {
			if (!add_line(&lines, &count, &cap, has_begin ? ms : -1, text)) {
				free(text);
				break;
			}
		} else {
			free(text);
		}
		if (!close) {
			break;
		}
		const char *close_end = strchr(close, '>');
		p = close_end ? close_end + 1 : close + 1;
	}
	if (count == 0) {
		free(lines);
		return false;
	}
	if (synced) {
		// A timed document should only carry timed lines; drop any stray
		// untimed paragraph so the binary search stays ordered.
		int kept = 0;
		for (int i = 0; i < count; i++) {
			if (lines[i].line.ms >= 0) {
				lines[kept++] = lines[i];
			} else {
				free((void *)lines[i].line.text);
			}
		}
		count = kept;
		if (count == 0) {
			free(lines);
			return false;
		}
		int32_t offset = ttml_lyric_offset_ms(ttml);
		if (offset) {
			for (int i = 0; i < count; i++) {
				int64_t ms = (int64_t)lines[i].line.ms + offset;
				lines[i].line.ms = ms < 0 ? 0 : (int32_t)ms;
			}
		}
		qsort(lines, (size_t)count, sizeof(*lines), by_time);
	}
	size_t total = 0;
	for (int i = 0; i < count; i++) {
		total += strlen(lines[i].line.text) + 1;
	}
	char *arena = malloc(total ? total : 1);
	if (!arena) {
		for (int i = 0; i < count; i++) {
			free((void *)lines[i].line.text);
		}
		free(lines);
		return false;
	}
	out->lines = count > 0 ? malloc((size_t)count * sizeof(*out->lines)) : NULL;
	if (!out->lines) {
		free(arena);
		for (int i = 0; i < count; i++) {
			free((void *)lines[i].line.text);
		}
		free(lines);
		return false;
	}
	size_t off = 0;
	for (int i = 0; i < count; i++) {
		size_t n = strlen(lines[i].line.text) + 1;
		memcpy(arena + off, lines[i].line.text, n);
		out->lines[i].ms = lines[i].line.ms;
		out->lines[i].text = arena + off;
		off += n;
		free((void *)lines[i].line.text);
	}
	free(lines);
	out->arena = arena;
	out->count = count;
	out->synced = synced;
	return true;
}

void lyrics_free(lyrics_t *lyrics) {
	if (!lyrics) {
		return;
	}
	free(lyrics->lines);
	free(lyrics->arena);
	memset(lyrics, 0, sizeof(*lyrics));
}

int lyrics_line_at(const lyrics_t *lyrics, int64_t ms) {
	if (!lyrics || !lyrics->synced || lyrics->count == 0 || ms < lyrics->lines[0].ms) {
		return -1;
	}
	int lo = 0;
	int hi = lyrics->count - 1;
	while (lo < hi) {
		int mid = (lo + hi + 1) / 2;
		if (lyrics->lines[mid].ms <= ms) {
			lo = mid;
		} else {
			hi = mid - 1;
		}
	}
	return lo;
}
