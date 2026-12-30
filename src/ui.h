/*
 * ui.h - the frame around qalam and obscura: one window, the palette of nebu,
 * veda, xfiles and moiety, emacs keys, a minibuffer, and a pointer that knows
 * a pen from its eraser, a finger and a mouse (XInput 2).
 *
 * Both programs carry the same copy of ui.c and ui.h.
 *
 * MIT License.
 */
#ifndef UI_H
#define UI_H

#include <cairo.h>
#include <stddef.h>

typedef struct { double r, g, b, a; } Color;
extern const Color c_bg, c_bg2, c_hdr_sel, c_region, c_fg, c_text, c_dim, c_grid,
	c_accent, c_warn, c_err, c_ok, c_magenta;

/* metrics, all from the interface font at Xft.dpi */
extern double line_h, char_w, pad, row_h, bar_h, lw;
extern double touch;        /* the side of a button for a finger: 9 mm */
extern double mm;           /* pixels per millimetre                   */

/* ------------------------------------------------------ commands and keys */

typedef struct { const char *name; void (*fn)(int arg); int arg; const char *doc; } Cmd;
typedef struct { const char *seq, *cmd; } Key;

/* ---------------------------------------------------------------- pointer */

enum { P_DOWN, P_MOVE, P_UP, P_HOVER, P_WHEEL, P_CANCEL };
enum { T_MOUSE, T_PEN, T_ERASER, T_TOUCH };
typedef struct {
	int type, tool;
	int id;             /* touch sequence                                 */
	int button;         /* 1 2 3; for the wheel +1 is down, -1 is up      */
	int ctrl, shift;
	double x, y;        /* pixels, with their fraction                    */
	double pressure;    /* 0..1, 0.5 for what has none                    */
	double t;           /* seconds                                        */
} Ptr;

/* ---------------------------------------------------------------- program */

typedef struct {
	const char *name, *title, *version;
	const Cmd *cmds;            /* NULL terminated                        */
	const Key *keys;            /* NULL terminated                        */
	const char *const *hints;   /* lines for pen and fingers in the help  */
	void (*icon)(cairo_t *cr);  /* the neon window icon, see IconFn       */
	void (*draw)(cairo_t *cr, double w, double h);
	void (*pointer)(const Ptr *p);
	void (*tick)(void);         /* about ten times a second               */
	void (*wake)(void);         /* after ui_wake(), in the main thread    */
	void (*quit)(void);         /* before the window goes                 */
} UiApp;

int  ui_open(const UiApp *app, int whole);          /* 0 when there is no display */
void ui_headless(const UiApp *app, double dpi);     /* fonts only                 */
void ui_run(void);
void ui_quit(void);
void ui_shot(const char *png, int w, int h);        /* draw the window to a file  */
int  ui_command(const char *line);                  /* "name argument", 0 unknown */
void ui_press(const char *k);                       /* a key, by its emacs name  */
int  ui_helping(void);                              /* the help is shown         */
void ui_feed(const Ptr *p);                         /* what the X server would    */
const char *ui_resource(const char *name);          /* ~/.Xresources, or NULL     */
char *ui_resource_path(const char *env, const char *res, const char *fallback);

/* the directory of the output: the environment, else what was chosen in the
 * program the last time, else the X resource, else the fallback */
char *ui_dir(const char *env, const char *res, const char *fallback);
int  ui_dir_keep(const char *dir);                  /* remember a choice; 0: could not */
char *ui_path(const char *typed);                   /* ~ and relative names made whole */
int  ui_mkdirs(const char *path);                   /* 0 unless it can be written to   */
int  ui_on_tmpfs(const char *path);                 /* gone at the next reboot?   */

void ui_redraw(void);
void ui_redraw_rect(double x, double y, double w, double h);
void ui_cursor(int shown);                           /* a pen needs no arrow       */
void ui_wake(void);                                 /* from any thread            */
int  ui_visible(cairo_t *cr, double x, double y, double w, double h);
double now_s(void);

void ui_msg(const Color *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* the minibuffer; what was typed goes to accept, which may be handed the
 * argument of ui_command() straight away. complete fills a list as you type */
typedef void (*AcceptFn)(const char *text);
typedef void (*CompleteFn)(const char *text, void (*add)(const char *name, const char *note));
void ui_ask(const char *label, const char *init, CompleteFn complete, AcceptFn accept);
void ui_files(const char *text, void (*add)(const char *name, const char *note));
void ui_dirs(const char *text, void (*add)(const char *name, const char *note));

/* ---------------------------------------------------------------- drawing */

void set_color(cairo_t *cr, const Color *c);
void fill_rect(cairo_t *cr, double x, double y, double w, double h, const Color *c);
void outline(cairo_t *cr, double x, double y, double w, double h, double t, const Color *c);
double text_w(cairo_t *cr, const char *s);
double draw_text(cairo_t *cr, const char *s, double x, double y, double w, const Color *c);
void draw_centred(cairo_t *cr, const char *s, double x, double y, double w, double h, const Color *c);
double chip(cairo_t *cr, const char *s, double x, double y, double h, const Color *fg, const Color *bg);
void top_bar(cairo_t *cr, double w, const char *thing, int dirty, const char *detail, const char *right);
void bottom_bar(cairo_t *cr, double y, double w, const char *state, const char *right);

/* icons live in a space of 24 x 24 and are stroked twice, halo and core */
typedef void (*IconFn)(cairo_t *cr);
void draw_icon(cairo_t *cr, IconFn fn, double x, double y, double size, const Color *c);

/* a button that runs a command, arg is handed on as its text; paints
 * nothing itself. button() paints icon and frame as well */
void hit(double x, double y, double w, double h, const char *cmd, const char *arg);
int  hit_is_down(double x, double y);
void button(cairo_t *cr, double x, double y, double s, IconFn fn, const Color *c, int on, const char *cmd);

#endif
