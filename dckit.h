/*
 * dckit.h - what the dc programs have in common: settings and color themes
 * SPDX-License-Identifier: MIT
 *
 * This file is copied into each program (see sync.sh), so nothing has to be
 * installed and every program builds and runs alone. Include it anywhere, and
 * in one source file after #define DCKIT_IMPLEMENTATION. Needs only libc, and
 * _GNU_SOURCE defined before the first include.
 *
 * Shared settings are in $XDG_CONFIG_HOME/dc/config or ~/.config/dc/config. If
 * that file is not there, a program keeps to its own settings and never makes
 * the file by itself. What the command line or the program's own configuration
 * says goes before the shared settings.
 */
#ifndef DCKIT_H
#define DCKIT_H

#include <stddef.h>
#include <stdint.h>

#define DCKIT_VERSION "0.2.0"

/* The roles of the colors in a theme. */
enum {
	DK_BG, DK_PANEL,          /* background; bars, popups */
	DK_LINE, DK_FAINT,        /* borders and empty bars; barely readable */
	DK_DIM, DK_TEXT, DK_BRIGHT,
	DK_ACCENT, DK_ACCENT2,    /* keys, titles; a second one beside it */
	DK_SEL_BG, DK_SEL_FG,     /* the selected row */
	DK_COOL, DK_GOOD, DK_WARN, DK_BAD, /* from idle to full, too */
	/* Series in charts, by the hue that most themes have there: cyan, green,
	 * blue, purple, yellow, orange, deep blue, teal. */
	DK_S1, DK_S2, DK_S3, DK_S4, DK_S5, DK_S6, DK_S7, DK_S8,
	DK_COLORS
};

enum {
	DK_DARK, DK_LIGHT,
	DK_MONO,     /* gray: tell things apart with bold and inverse as well */
	DK_TERMINAL, /* use the 16 colors of the terminal and its background */
	DK_DEFAULT   /* the look the program has had from the beginning */
};

struct dk_theme {
	char name[24];
	int kind;
	uint32_t c[DK_COLORS]; /* 0xRRGGBB */
};

/* Theme 0 is always "default". The user's own themes, NAME.theme files in the
 * directory themes beside the shared settings, come last. */
int dk_theme_count(void);
const struct dk_theme *dk_theme_get(int i); /* any other number gives 0 */
int dk_theme_find(const char *name);        /* also by an old name; or -1 */

/* Shared settings. -1 and "" mean that nothing is said. */
struct dk_config {
	int found;       /* the file is there */
	int theme;
	int background;  /* 1 = that of the theme, 0 = that of the terminal */
	int color;       /* 0 = none, or 4, 8, 24 bits */
	int mouse, ascii;
};

/* Reads the shared settings and the user's themes. Mistakes in them are passed
 * over, because the file may be newer than the program. */
void dk_load(struct dk_config *c);
void dk_config_path(char *out, size_t size); /* "" if there is no home */
/* The same for a program's own file, ~/.config/PROGRAM/config. */
void dk_own_path(char *out, size_t size, const char *program);

/* Sets "key = value" in a file. The last line with the key is replaced, or a
 * line is added; all else stays. The file is made if needed, replaced in one
 * step, and keeps its permissions. Returns 0, or -1 and errno. */
int dk_set(const char *path, const char *key, const char *value);

/* The value of a key in a file. Returns 1 if the key is there. */
int dk_get(const char *path, const char *key, char *out, size_t size);

/*
 * Keeps a theme the user chose. It goes to the shared settings, unless they are
 * not in use or the program's own file (own) has a theme: then it goes there.
 * Returns 0 and in msg what to tell the user, or -1.
 */
int dk_save_theme(const char *own, const char *name, char *msg, size_t size);

int dk_color_bits(void);    /* what the terminal can show: 0, 4, 8 or 24 */
int dk_256(uint32_t c);     /* nearest of the colors 16-255 */
uint32_t dk_mix(uint32_t a, uint32_t b, double t);
/* SGR parameters without ESC [ and m, such as 38;5;80. Bits is 8 or 24. */
const char *dk_sgr(char *out, size_t size, uint32_t c, int background, int bits);

#endif /* DCKIT_H */

#if defined DCKIT_IMPLEMENTATION && !defined DCKIT_IMPLEMENTED
#define DCKIT_IMPLEMENTED

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define DK_MAX_USER 32
#define DK_MAX_FILE (1 << 20)

static const struct dk_theme dk_builtin[] = {
	{ "default", DK_DEFAULT, {
	  0x0b1020, 0x151d33, 0x2a3757, 0x4a5878, 0x7c8bab, 0xd6deeb, 0xffffff, 0x5ccfe6,
	  0xb48cff, 0x24375f, 0xffffff, 0x3a7bd5, 0x7fd88f, 0xffc66d, 0xff6b7a,
	  0x5ccfe6, 0x7fd88f, 0x4f9dff, 0xb48cff, 0xffd866, 0xffa657, 0x3f6fe0, 0x3ddbb4 } },
	{ "midnight", DK_DARK, {
	  0x0b1020, 0x151d33, 0x2a3757, 0x4a5878, 0x7c8bab, 0xd6deeb, 0xffffff, 0x5ccfe6,
	  0xb48cff, 0x24375f, 0xffffff, 0x3a7bd5, 0x7fd88f, 0xffc66d, 0xff6b7a,
	  0x5ccfe6, 0x7fd88f, 0x4f9dff, 0xb48cff, 0xffd866, 0xffa657, 0x3f6fe0, 0x3ddbb4 } },
	{ "nord", DK_DARK, {
	  0x2e3440, 0x3b4252, 0x434c5e, 0x616e88, 0x8c99b3, 0xd8dee9, 0xeceff4, 0x88c0d0,
	  0xb48ead, 0x4c5f7e, 0xeceff4, 0x5e81ac, 0xa3be8c, 0xebcb8b, 0xd0707a,
	  0x88c0d0, 0xa3be8c, 0x81a1c1, 0xb48ead, 0xebcb8b, 0xd08770, 0x5e81ac, 0x8fbcbb } },
	{ "gruvbox", DK_DARK, {
	  0x282828, 0x3c3836, 0x504945, 0x7c6f64, 0xa89984, 0xebdbb2, 0xfbf1c7, 0xfabd2f,
	  0x83a598, 0x5a4e3c, 0xfbf1c7, 0x458588, 0xb8bb26, 0xfabd2f, 0xfb4934,
	  0x8ec07c, 0xb8bb26, 0x83a598, 0xd3869b, 0xfabd2f, 0xfe8019, 0x458588, 0x689d6a } },
	{ "dracula", DK_DARK, {
	  0x282a36, 0x343746, 0x44475a, 0x6272a4, 0x8a93b8, 0xf8f8f2, 0xffffff, 0xbd93f9,
	  0xff79c6, 0x515577, 0xffffff, 0x6272a4, 0x50fa7b, 0xf1fa8c, 0xff5555,
	  0x8be9fd, 0x50fa7b, 0xbd93f9, 0xff79c6, 0xf1fa8c, 0xffb86c, 0x7a8fd0, 0x3fcfa8 } },
	{ "solarized", DK_DARK, {
	  0x002b36, 0x073642, 0x12444f, 0x586e75, 0x7b9097, 0xa3b1b3, 0xeee8d5, 0x268bd2,
	  0x2aa198, 0x0d4f5f, 0xfdf6e3, 0x268bd2, 0x859900, 0xb58900, 0xe0524a,
	  0x2aa198, 0x859900, 0x268bd2, 0x6c71c4, 0xb58900, 0xcb4b16, 0xd33682, 0x5fb3a8 } },
	{ "ember", DK_DARK, {
	  0x140d0d, 0x221716, 0x3b2926, 0x6b4f49, 0xa08279, 0xe0cbc2, 0xfff6ef, 0xffa65c,
	  0xff7d9c, 0x664431, 0xfff6ef, 0x8a5a3c, 0xdcbc33, 0xff9a3d, 0xff4b4b, 0x6b7701,
	  0xa9a815, 0xfd95dc, 0xc55c97, 0xdcbc33, 0xe9833d, 0xe876a7, 0x968800 } },
	{ "paper", DK_LIGHT, {
	  0xf7f4ec, 0xeae5d8, 0xd3ccba, 0xa39b88, 0x736c5e, 0x3a362f, 0x14120f, 0x0b6fa8,
	  0x9445ad, 0xa7b7b6, 0x14120f, 0x6fa3c8, 0x2f9e6e, 0xb87400, 0xd23c3c, 0x0b90a2,
	  0x44b879, 0x719cf5, 0xa262b6, 0x8f8207, 0xe3814a, 0x7473d1, 0x01967b } },
	{ "green", DK_DARK, {
	  0x000d01, 0x021a04, 0x0e3111, 0x3b603d, 0x769676, 0xbdd1bd, 0xeff8ef, 0x75fa69,
	  0xdfe044, 0x245d24, 0xeff8ef, 0x1e7729, 0x45c244, 0xbaed3f, 0xf9c718, 0x0ee3c0,
	  0x3fcd63, 0x0dae8c, 0x0fcb9c, 0xfbdf0a, 0x8d8303, 0x0a976c, 0x67ffb8 } },
	{ "snow", DK_LIGHT, {
	  0xf0f6fc, 0xe3e9ef, 0xc7cfd7, 0x9299a1, 0x5e646a, 0x333639, 0x111213, 0x0961bb,
	  0x8a3db8, 0x9db6d0, 0x111213, 0x60a7d6, 0x179765, 0xb07708, 0xd42f34, 0x0aa2c3,
	  0x56a761, 0x5894e0, 0xc393e9, 0xc7a83a, 0xe89452, 0x90a4fd, 0x47c496 } },
	{ "amber", DK_DARK, {
	  0x0f0900, 0x1a1000, 0x4f3508, 0x7a5414, 0xa87420, 0xffb52e, 0xffe3a6, 0xffd070,
	  0xe09a20, 0x5a3b00, 0xffe3a6, 0x8a5c0c, 0xd98f1c, 0xffd98a, 0xff6a3d,
	  0xffb52e, 0xb37a14, 0xffd98a, 0xc98a2a, 0xf2e069, 0xe0702a, 0x8a5c0c, 0xffe9bd } },
	{ "contrast", DK_DARK, {
	  0x000000, 0x1c1c1c, 0x424242, 0x808080, 0xb9b9b9, 0xf0f0f0, 0xffffff, 0x14fdfd,
	  0xf7ea3c, 0x376b6b, 0xffffff, 0x2da6fa, 0x45f45c, 0xffdc4f, 0xff5352, 0x09b2c7,
	  0x0ff091, 0xb1cbfe, 0xd567f5, 0xb1a103, 0xffb894, 0x908ffe, 0x09b898 } },
	/* Nothing depends on telling red from green. After Okabe and Ito. */
	{ "colorblind", DK_DARK, {
	  0x0e1116, 0x191e26, 0x323a46, 0x5b6675, 0x8d98a8, 0xd8dee6, 0xffffff, 0x56b4e9,
	  0xcc79a7, 0x23425c, 0xffffff, 0x2f6f9f, 0x4db4ff, 0xf0e442, 0xf08030,
	  0x56b4e9, 0x009e73, 0x7f9cff, 0xcc79a7, 0xf0e442, 0xe69f00, 0x0072b2, 0x66d9c0 } },
	{ "mono", DK_MONO, {
	  0x000000, 0x1c1c1c, 0x3a3a3a, 0x6c6c6c, 0x949494, 0xd0d0d0, 0xffffff, 0xffffff,
	  0xbcbcbc, 0x444444, 0xffffff, 0x767676, 0xbcbcbc, 0xeeeeee, 0xffffff,
	  0xbcbcbc, 0xd0d0d0, 0xa8a8a8, 0xe4e4e4, 0x949494, 0xc6c6c6, 0x808080, 0xf4f4f4 } },
	{ "terminal", DK_TERMINAL, {
	  0x000000, 0x000000, 0x555555, 0x555555, 0x555555, 0xaaaaaa, 0xffffff, 0x00aaaa,
	  0xaa00aa, 0x0000aa, 0xffffff, 0x0000aa, 0x00aa00, 0xaa5500, 0xaa0000,
	  0x00aaaa, 0x00aa00, 0x0000aa, 0xaa00aa, 0xaa5500, 0xff5555, 0x5555ff, 0x55ffff } },
	{ "aurora", DK_DARK, {
	  0x0d1017, 0x171c27, 0x2a3142, 0x4b556b, 0x7d89a3, 0xc3cbdb, 0xf4f7ff, 0x7dd3fc,
	  0xc4a1ff, 0x3c546a, 0xf4f7ff, 0x3b82c4, 0x34d3a0, 0xf5b83d, 0xff5d6c, 0x04c7df,
	  0x1eb06b, 0x6391f4, 0xda8ff0, 0xc5b316, 0xdf7333, 0xa5a7fe, 0x0eceaa } },
	{ "forest", DK_DARK, {
	  0x08120a, 0x111d13, 0x243427, 0x4c5d4f, 0x849487, 0xcad4cc, 0xf5faf6, 0xa4d76a,
	  0xe4b750, 0x405735, 0xf5faf6, 0x258b86, 0x68c36d, 0xe7bf4a, 0xe76444, 0x0a98a0,
	  0x499a5f, 0x45d6d3, 0xffa383, 0x98871c, 0xda8d52, 0x20b9ab, 0x0c9c83 } },
	{ "candy", DK_DARK, {
	  0x1b131c, 0x261d28, 0x3d303f, 0x685b6c, 0xa699a9, 0xdfd8e1, 0xfaf7fb, 0xffafd4,
	  0x84d7fe, 0x674b5f, 0xfaf7fb, 0x86acea, 0x7deabd, 0xf7dd7d, 0xfe7b94, 0x50d2e6,
	  0x93ebb5, 0xbfd5ff, 0xdda6ee, 0xccc064, 0xfec6aa, 0xb3b6ff, 0x61d6b8 } },
	{ "lagoon", DK_DARK, {
	  0x07131a, 0x0e2029, 0x1b3642, 0x3f6070, 0x7197a6, 0xbcd6de, 0xf0fcff, 0x4aded0,
	  0x909df2, 0x255a61, 0xf0fcff, 0x2b75b7, 0x40bd96, 0xe8c86a, 0xff7a6b, 0x068092,
	  0x86db99, 0xa0c6fe, 0xbf8ddd, 0x33a06d, 0x92579d, 0x909df2, 0x40bd96 } },
	{ "neon", DK_DARK, {
	  0x14091f, 0x1f132c, 0x362648, 0x604f74, 0x9787aa, 0xd6cce2, 0xfaf7ff, 0x10e7e7,
	  0xff5dc4, 0x2d506a, 0xfaf7ff, 0x845cf7, 0x14dfe0, 0xff71d6, 0xfe4f6d, 0x01d3f8,
	  0x04deae, 0x9bbeff, 0xd5a6fe, 0xff5547, 0xfe9fa3, 0x798dfe, 0x01b09d } },
	{ "fjord", DK_DARK, {
	  0x1d2734, 0x263140, 0x344457, 0x5a6a80, 0x94a3b7, 0xcfd8e5, 0xf1f5fb, 0x7fcbde,
	  0xcf9ed1, 0x446174, 0xf1f5fb, 0x6690bb, 0x8ec899, 0xecc980, 0xdd7577, 0x82d7e6,
	  0x84c29b, 0x96b1e8, 0xdfb6ec, 0xd2ca89, 0xdea182, 0xbec1fe, 0x8adac3 } },
	{ "harvest", DK_DARK, {
	  0x201910, 0x2a2318, 0x413628, 0x6a5e4f, 0xa19788, 0xdad3ca, 0xf4f1ed, 0xf7b83d,
	  0xeb8656, 0x69522c, 0xf4f1ed, 0x4697a0, 0xa6be4e, 0xf5ae39, 0xf14f43, 0x2fc9e2,
	  0x81c980, 0x6f97e5, 0xd19cec, 0xb3962a, 0xd08441, 0xa5abff, 0x40ceb4 } },
	{ "tokyo-night", DK_DARK, {
	  0x1a1b26, 0x24283b, 0x2f3549, 0x565f89, 0x828bb8, 0xc0caf5, 0xe6ebff, 0x7aa2f7,
	  0xbb9af7, 0x33406b, 0xffffff, 0x3d59a1, 0x9ece6a, 0xe0af68, 0xf7768e,
	  0x7dcfff, 0x9ece6a, 0x7aa2f7, 0xbb9af7, 0xe0af68, 0xff9e64, 0x5a7bd8, 0x73daca } },
	{ "catppuccin", DK_DARK, {
	  0x1e1e2e, 0x2a2b3c, 0x3b3d54, 0x6c7086, 0x9399b2, 0xcdd6f4, 0xffffff, 0xcba6f7,
	  0x89b4fa, 0x45475a, 0xffffff, 0x5a7fc4, 0xa6e3a1, 0xf9e2af, 0xf38ba8,
	  0x89dceb, 0xa6e3a1, 0x89b4fa, 0xcba6f7, 0xf9e2af, 0xfab387, 0x6c8fe0, 0x94e2d5 } },
	{ "rose-pine", DK_DARK, {
	  0x191724, 0x26233a, 0x37334c, 0x6e6a86, 0x908caa, 0xe0def4, 0xffffff, 0xebbcba,
	  0xc4a7e7, 0x403d58, 0xffffff, 0x31748f, 0x9ccfd8, 0xf6c177, 0xeb6f92,
	  0x9ccfd8, 0x6fb08a, 0x6b9fd0, 0xc4a7e7, 0xf6c177, 0xebbcba, 0x3e8fb0, 0x56b0a0 } },
	{ "slate", DK_DARK, {
	  0x1c1f24, 0x2b3039, 0x3c434f, 0x5d6572, 0x8f97a4, 0xd5d9e0, 0xffffff, 0x8fb4e3,
	  0xb49ad6, 0x3a4657, 0xffffff, 0x5f86b3, 0x9cc78b, 0xe0c078, 0xe2777a,
	  0x5fd0cf, 0x9cc78b, 0x7ba7d9, 0xb49ad6, 0xe0c078, 0xd9a16c, 0x5f7fc0, 0x76bfae } },
	/* The bright colors of an old TV. */
	{ "teletext", DK_DARK, {
	  0x000000, 0x00005f, 0x303080, 0x5f5fd7, 0x00b7b7, 0xffffff, 0xffff00, 0x00ffff,
	  0xff40ff, 0x0000d7, 0xffff00, 0x5f87ff, 0x00ff00, 0xffff00, 0xff4040,
	  0x00ffff, 0x00ff00, 0x5f87ff, 0xff40ff, 0xffff00, 0xff8700, 0x4f6fff, 0x00d7af } },
};
#define DK_NBUILTIN ((int)(sizeof dk_builtin / sizeof *dk_builtin))

/* Names that the programs used before they had the same themes. */
static const char *const dk_alias[][2] = {
	{ "light", "snow" }, { "phosphor", "green" }, { "ocean", "lagoon" },
	{ "blue", "midnight" }, { "dark", "midnight" },
	{ "Tokyo Night", "tokyo-night" }, { "Catppuccin Mocha", "catppuccin" },
	{ "Rose Pine", "rose-pine" }, { "Solarized Dark", "solarized" },
	{ "Synthwave", "neon" }, { "Matrix", "green" }
};

static struct dk_theme dk_user[DK_MAX_USER];
static int dk_nuser;

int dk_theme_count(void) { return DK_NBUILTIN + dk_nuser; }

const struct dk_theme *dk_theme_get(int i)
{
	if (i < 0 || i >= dk_theme_count())
		i = 0;
	return i < DK_NBUILTIN ? &dk_builtin[i] : &dk_user[i - DK_NBUILTIN];
}

int dk_theme_find(const char *name)
{
	for (int i = 0; i < dk_theme_count(); i++)
		if (!strcasecmp(name, dk_theme_get(i)->name))
			return i;
	for (size_t i = 0; i < sizeof dk_alias / sizeof *dk_alias; i++)
		if (!strcasecmp(name, dk_alias[i][0]))
			return dk_theme_find(dk_alias[i][1]);
	return -1;
}

/* ------------------------------------------------------------------ files */

/* DIR/SUB/NAME; returns 0 if there is no home or the name is too long. */
static int dk_path_in(char *out, size_t size, const char *sub, const char *name)
{
	const char *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
	int n = x && *x == '/' ? snprintf(out, size, "%s/%s/%s", x, sub, name) :
	        h && *h ? snprintf(out, size, "%s/.config/%s/%s", h, sub, name) : -1;
	if (n > 0 && (size_t)n < size)
		return 1;
	*out = 0;
	return 0;
}

static int dk_path(char *out, size_t size, const char *name)
{
	return dk_path_in(out, size, "dc", name);
}

void dk_config_path(char *out, size_t size) { dk_path(out, size, "config"); }

void dk_own_path(char *out, size_t size, const char *program)
{
	dk_path_in(out, size, program, "config");
}

/* The whole file as a string to be freed, or NULL and errno. */
static char *dk_read(const char *path, size_t *len, mode_t *mode)
{
	struct stat st;
	char *text = NULL;
	size_t n = 0;
	ssize_t r = -1;
	/* O_NONBLOCK: a pipe with this name must not stop the program. */
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK), e;

	if (fd < 0)
		return NULL;
	if (fstat(fd, &st))
		goto end;
	if (!S_ISREG(st.st_mode) || st.st_size > DK_MAX_FILE) {
		errno = S_ISREG(st.st_mode) ? EFBIG : EINVAL;
		goto end;
	}
	text = malloc((size_t)st.st_size + 1);
	if (!text)
		goto end;
	while (n < (size_t)st.st_size &&
	       (r = read(fd, text + n, (size_t)st.st_size - n)) > 0)
		n += (size_t)r;
	if (r < 0 && st.st_size) {
		e = errno;
		free(text);
		text = NULL;
		errno = e;
		goto end;
	}
	text[n] = 0;
	*len = n;
	if (mode)
		*mode = st.st_mode & 07777;
end:
	e = errno;
	close(fd);
	errno = e;
	return text;
}

static size_t dk_blank(const char *s, size_t n)
{
	size_t i = 0;
	while (i < n && (s[i] == ' ' || s[i] == '\t'))
		i++;
	return i;
}

/*
 * Splits the line that begins at s: "key = value", where # begins a comment at
 * the beginning of the line or after a space and another space or a word; a
 * color such as #ff8800 is a value. Dashes before the key are left out.
 * Returns the length of the line without its end.
 */
static size_t dk_line(const char *s, const char **key, size_t *klen,
                      const char **val, size_t *vlen)
{
	size_t n = strcspn(s, "\n"), end = n, i = dk_blank(s, n), k;

	*klen = *vlen = 0;
	*key = *val = s;
	if (i == n || s[i] == '#')
		return n;
	if (i + 1 < n && s[i] == '-' && s[i + 1] == '-')
		i += 2;
	*key = s + i;
	for (k = i; k < n && !strchr("= \t\r", s[k]); k++)
		;
	*klen = k - i;
	i = k + dk_blank(s + k, n - k);
	if (i == n || s[i] != '=')
		return n;
	i++;
	i += dk_blank(s + i, n - i);
	for (k = i + 1; k < n; k++)
		if (s[k] == '#' && (s[k - 1] == ' ' || s[k - 1] == '\t')) {
			end = k;
			break;
		}
	while (end > i && strchr(" \t\r", s[end - 1]))
		end--;
	if (end > i + 1 && (s[i] == '"' || s[i] == '\'') && s[end - 1] == s[i]) {
		i++;
		end--;
	}
	*val = s + i;
	*vlen = end > i ? end - i : 0;
	return n;
}

int dk_get(const char *path, const char *key, char *out, size_t size)
{
	size_t len, klen, vlen;
	const char *k, *v;
	char *text = dk_read(path, &len, NULL);
	int found = 0;

	*out = 0;
	if (!text)
		return 0;
	for (const char *s = text;; s++) {
		s += dk_line(s, &k, &klen, &v, &vlen);
		if (klen == strlen(key) && !memcmp(k, key, klen) && vlen < size) {
			memcpy(out, v, vlen);
			out[vlen] = 0;
			found = 1;
		}
		if (!*s)
			break;
	}
	free(text);
	return found;
}

int dk_set(const char *path, const char *key, const char *value)
{
	char real[PATH_MAX], tmp[PATH_MAX + 8];
	size_t len = 0, at = 0, cut = 0, klen, vlen;
	const char *k, *v;
	mode_t mode = 0644;
	int hit = 0, crlf = 0, fd, e;
	char *text;
	FILE *f;

	/* Follow a link, so that it is not replaced with a file. */
	if (!realpath(path, real)) {
		if (errno != ENOENT)
			return -1;
		if (snprintf(real, sizeof real, "%s", path) >= (int)sizeof real) {
			errno = ENAMETOOLONG;
			return -1;
		}
		for (char *p = real + 1; *p; p++)
			if (*p == '/') {
				*p = 0;
				if (mkdir(real, 0755) && errno != EEXIST)
					return -1;
				*p = '/';
			}
	}
	text = dk_read(real, &len, &mode);
	if (!text && errno != ENOENT)
		return -1;
	for (const char *s = text ? text : "";; s++) {
		size_t n = dk_line(s, &k, &klen, &v, &vlen);
		if (klen == strlen(key) && !memcmp(k, key, klen)) {
			hit = 1;
			at = (size_t)(s - text);
			crlf = n && s[n - 1] == '\r';
			cut = n - (size_t)crlf;
		}
		s += n;
		if (!*s)
			break;
	}
	if (!hit)
		at = len;
	snprintf(tmp, sizeof tmp, "%s.XXXXXX", real);
	fd = mkostemp(tmp, O_CLOEXEC);
	f = fd < 0 ? NULL : fdopen(fd, "w");
	if (!f) {
		e = errno;
		if (fd >= 0) {
			close(fd);
			unlink(tmp);
		}
		free(text);
		errno = e;
		return -1;
	}
	if (at)
		fwrite(text, 1, at, f);
	if (!hit && len && text[len - 1] != '\n')
		fputc('\n', f);
	fprintf(f, "%s = %s", key, value);
	if (hit)
		fwrite(text + at + cut, 1, len - at - cut, f);
	else
		fputc('\n', f);
	free(text);
	e = ferror(f) ? EIO : fchmod(fd, mode) ? errno : 0;
	if (fclose(f) && !e)
		e = errno;
	if (!e && rename(tmp, real))
		e = errno;
	if (e) {
		unlink(tmp);
		errno = e;
		return -1;
	}
	return 0;
}

/* --------------------------------------------------------------- settings */

static int dk_switch(const char *v)
{
	static const char *const yes[] = { "yes", "on", "true", "1" };
	static const char *const no[] = { "no", "off", "false", "0" };
	for (int i = 0; i < 4; i++) {
		if (!strcasecmp(v, yes[i]))
			return 1;
		if (!strcasecmp(v, no[i]))
			return 0;
	}
	return -1;
}

static const char *const dk_roles[DK_COLORS] = {
	"background", "panel", "line", "faint", "dim", "text", "bright",
	"accent", "accent2", "selection_bg", "selection_fg",
	"cool", "good", "warn", "bad", "series1", "series2", "series3",
	"series4", "series5", "series6", "series7", "series8"
};

/* A theme of the user. What it does not say is as in midnight. */
static void dk_read_theme(const char *path, const char *name, size_t nlen)
{
	struct dk_theme *t = &dk_user[dk_nuser];
	const uint32_t *c = t->c;
	char v[32];

	if (dk_nuser == DK_MAX_USER || !nlen || nlen >= sizeof t->name)
		return;
	*t = dk_builtin[1];
	memcpy(t->name, name, nlen);
	t->name[nlen] = 0;
	/* The name is shown on the screen, and written to settings. */
	if (strspn(t->name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
	           "0123456789_-") != nlen || dk_theme_find(t->name) >= 0)
		return;
	for (int i = 0; i < DK_COLORS; i++) {
		const char *h = v;
		if (!dk_get(path, dk_roles[i], v, sizeof v))
			continue;
		h += *h == '#';
		if (strlen(h) == 6 && strspn(h, "0123456789abcdefABCDEF") == 6)
			t->c[i] = (uint32_t)strtoul(h, NULL, 16);
	}
	t->kind = (c[DK_BG] >> 16 & 255) * 3 + (c[DK_BG] >> 8 & 255) * 6 +
	          (c[DK_BG] & 255) > 1280 ? DK_LIGHT : DK_DARK;
	dk_nuser++;
}

static int dk_by_name(const void *a, const void *b)
{
	return strcmp(((const struct dk_theme *)a)->name,
	              ((const struct dk_theme *)b)->name);
}

void dk_load(struct dk_config *c)
{
	char path[PATH_MAX], file[PATH_MAX + 300], v[64];
	struct dirent *e;
	DIR *d;

	*c = (struct dk_config){ 0, -1, -1, -1, -1, -1 };
	dk_nuser = 0;
	if (dk_path(path, sizeof path, "themes") && (d = opendir(path))) {
		while ((e = readdir(d))) {
			size_t n = strlen(e->d_name);
			if (n < 7 || strcmp(e->d_name + n - 6, ".theme"))
				continue;
			snprintf(file, sizeof file, "%s/%s", path, e->d_name);
			dk_read_theme(file, e->d_name, n - 6);
		}
		closedir(d);
		qsort(dk_user, (size_t)dk_nuser, sizeof *dk_user, dk_by_name);
	}
	if (!dk_path(path, sizeof path, "config") || access(path, F_OK))
		return;
	c->found = 1;
	if (dk_get(path, "theme", v, sizeof v))
		c->theme = dk_theme_find(v);
	if (dk_get(path, "background", v, sizeof v))
		c->background = !strcasecmp(v, "theme") ? 1 :
		                !strcasecmp(v, "terminal") ? 0 : -1;
	if (dk_get(path, "color", v, sizeof v))
		c->color = !strcasecmp(v, "none") ? 0 : !strcmp(v, "16") ? 4 :
		           !strcmp(v, "256") ? 8 : !strcasecmp(v, "true") ? 24 : -1;
	if (dk_get(path, "mouse", v, sizeof v))
		c->mouse = dk_switch(v);
	if (dk_get(path, "ascii", v, sizeof v))
		c->ascii = dk_switch(v);
}

int dk_save_theme(const char *own, const char *name, char *msg, size_t size)
{
	char shared[PATH_MAX], v[64];
	int all = dk_path(shared, sizeof shared, "config") &&
	          !access(shared, F_OK) && !(own && dk_get(own, "theme", v, sizeof v));
	const char *path = all ? shared : own;

	if (!path || !*path) {
		snprintf(msg, size, "not saved: no home directory");
		return -1;
	}
	if (dk_set(path, "theme", name)) {
		snprintf(msg, size, "not saved: %s", strerror(errno));
		return -1;
	}
	snprintf(msg, size, all ? "saved for all dc programs" : "saved");
	return 0;
}

/* ----------------------------------------------------------------- colors */

int dk_color_bits(void)
{
	static const char *const full[] = {
		"direct", "truecolor", "kitty", "alacritty", "foot", "ghostty",
		"wezterm", "contour"
	};
	const char *nc = getenv("NO_COLOR"), *t = getenv("TERM");
	const char *ct = getenv("COLORTERM");

	if ((nc && *nc) || !t || !strcmp(t, "dumb") || !strncmp(t, "vt", 2))
		return 0;
	if (ct && (!strcmp(ct, "truecolor") || !strcmp(ct, "24bit")))
		return 24;
	for (size_t i = 0; i < sizeof full / sizeof *full; i++)
		if (strstr(t, full[i]))
			return 24;
	if (getenv("WT_SESSION") && !getenv("TMUX") && !strncmp(t, "xterm", 5))
		return 24;
	return strstr(t, "256") ? 8 : 4;
}

uint32_t dk_mix(uint32_t a, uint32_t b, double t)
{
	uint32_t r = 0;
	int k = (int)((t < 0 ? 0 : t > 1 ? 1 : t) * 256);
	for (int s = 0; s < 24; s += 8) {
		int x = (int)(a >> s & 255), y = (int)(b >> s & 255);
		r |= (uint32_t)(x + (y - x) * k / 256) << s;
	}
	return r;
}

static int dk_distance(uint32_t a, uint32_t b)
{
	int r = (int)(a >> 16 & 255) - (int)(b >> 16 & 255);
	int g = (int)(a >> 8 & 255) - (int)(b >> 8 & 255);
	int l = (int)(a & 255) - (int)(b & 255);
	return 3 * r * r + 6 * g * g + 2 * l * l;
}

int dk_256(uint32_t c)
{
	static const int step[6] = { 0, 95, 135, 175, 215, 255 };
	int best = 16, least = INT_MAX;

	for (int i = 16; i < 256; i++) {
		int n = i - 16, d;
		uint32_t x = i >= 232 ? (uint32_t)(8 + 10 * (i - 232)) * 0x10101u :
		             (uint32_t)(step[n / 36] << 16 | step[n / 6 % 6] << 8 |
		                        step[n % 6]);
		d = dk_distance(c, x);
		if (d < least) {
			least = d;
			best = i;
		}
	}
	return best;
}

const char *dk_sgr(char *out, size_t size, uint32_t c, int background, int bits)
{
	int n = background ? 48 : 38;
	if (bits == 24)
		snprintf(out, size, "%d;2;%d;%d;%d", n, (int)(c >> 16 & 255),
		         (int)(c >> 8 & 255), (int)(c & 255));
	else
		snprintf(out, size, "%d;5;%d", n, dk_256(c));
	return out;
}

#endif /* DCKIT_IMPLEMENTATION */
