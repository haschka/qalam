/*
 * qalam - a notebook for a pen, on X11
 *
 * Ink as wide as the pen is pressed, the other end of the pen rubs it out,
 * fingers turn the sheets. A sheet is saved when the pen rests.
 *
 * MIT License, see LICENSE.
 */
#define _GNU_SOURCE
#include "book.h"
#include "ui.h"

#include <dirent.h>
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef VERSION
#define VERSION "0.1"
#endif

enum { PEN, MARKER, RUBBER, LINE, RECT, ELLIPSE, LASSO };
static const char *const tool_names[] = { "pen", "marker", "rubber", "line", "rectangle", "ellipse", "lasso" };

static const struct { const char *name; unsigned rgb; } colours[] = {
	{ "black", 0x000000 }, { "blue", 0x1a5fb4 }, { "red", 0xc01c28 }, { "green", 0x26803c },
	{ "orange", 0xe66100 }, { "violet", 0x813d9c }, { "sky", 0x66ccff }, { "yellow", 0xf6d32d },
};
#define N_COL ((int)(sizeof colours / sizeof *colours))
static const float widths[] = { 0.3f, 0.6f, 1.0f, 1.8f, 3.5f };
#define N_WID ((int)(sizeof widths / sizeof *widths))

static char *root;                  /* where the books are */
static Book book;
static int tool = PEN, colour, marker_colour = 7, wid = 1;
static double rub_r = 2.5;          /* mm */
static int fingers_draw, overview, style_open, volatile_dir;
static double over_y, over_max;

/* the view: window pixels = (ox, oy) + k * mm, relative to the canvas */
static double cx, cy, cw, ch;       /* the canvas in the window */
static double ox, oy, k = 1;
static int fitted = 1;
static cairo_surface_t *page;       /* the canvas as painted    */
static int page_ok;

static double changed;              /* when, for the saving     */
static double pen_t = -10;          /* the pen was here, so what touches is a hand */

/* what is going on */
enum { IDLE, INK, RUB, SHAPE, LASSOING, MOVE, PAN, SWIPE, PINCH, SCROLL };
static int doing, do_id;
static Pt *pts;
static int npts, ptcap;
static Pt at0, last;                /* mm */
static double px0, py0;             /* pixels */
static int rubbed;
static double hover[3];             /* the rubber's ring: x, y, shown */

static char *sel;                   /* one flag for every stroke */
static int nsel, sel_n;
static double sbox[4], mvx, mvy;
static Ink clip;

static struct { int id; double x, y; } fing[2];
static int nfing;
static double pinch_d, pinch_k, pinch_ox, pinch_oy, pinch_x, pinch_y;

static int last_deleted;

static Sheet *cur(void) { return book_sheet(&book, book.cur); }

/* ------------------------------------------------------------------- view */

static void
fit(void)
{
	Sheet *s = cur();
	double m = 1.5 * mm;
	if(!s || cw < 10 || ch < 10) return;
	k = fmin((cw - 2 * m) / s->w, (ch - 2 * m) / s->h);
	if(s->h > s->w && cw > ch) k = (cw - 2 * m) / s->w; /* an upright sheet across the screen, to be scrolled */
	ox = (cw - k * s->w) / 2;
	oy = fmax(m, (ch - k * s->h) / 2);
	fitted = 1, page_ok = 0;
}

static Pt
to_mm(const Ptr *p)
{
	return (Pt){ (float)((p->x - cx - ox) / k), (float)((p->y - cy - oy) / k), (float)p->pressure };
}

/* paint a box of the sheet, in mm, into the canvas again */
static void
repaint(double x0, double y0, double x1, double y1)
{
	Sheet *s = cur();
	cairo_t *cr;
	double a, b, c, d;
	if(!page || !s) return;
	a = floor(ox + k * x0) - 2, b = floor(oy + k * y0) - 2;
	c = ceil(ox + k * x1) + 2, d = ceil(oy + k * y1) + 2;
	cr = cairo_create(page);
	cairo_rectangle(cr, a, b, c - a, d - b);
	cairo_clip(cr);
	set_color(cr, &c_bg);
	cairo_paint(cr);
	cairo_translate(cr, ox, oy);
	cairo_scale(cr, k, k);
	cairo_rectangle(cr, 0, 0, s->w, s->h);
	cairo_clip(cr);
	paper_draw(cr, s);
	ink_draw(cr, s);
	cairo_destroy(cr);
	ui_redraw_rect(cx + a, cy + b, c - a, d - b);
}

static void
repaint_all(void)
{
	page_ok = 0;
	ui_redraw();
}

static void
clamp_view(void)
{
	Sheet *s = cur();
	double m = 20 * mm;
	if(!s) return;
	ox = fmin(cw - m, fmax(ox, m - k * s->w));
	oy = fmin(ch - m, fmax(oy, m - k * s->h));
}

static void
zoom_at(double x, double y, double f)
{
	double n = fmax(mm / 6, fmin(k * f, mm * 12));
	ox = x - (x - ox) * n / k, oy = y - (y - oy) * n / k;
	k = n, fitted = 0;
	clamp_view();
	repaint_all();
}

/* -------------------------------------------------------------- selection */

static void
unselect(void)
{
	if(nsel) ui_redraw();
	free(sel);
	sel = NULL, nsel = sel_n = 0, mvx = mvy = 0;
}

static void
sel_bounds(void)
{
	Sheet *s = cur();
	sbox[0] = sbox[1] = 1e9, sbox[2] = sbox[3] = -1e9;
	for(int i = 0; i < sel_n; i++) if(sel[i]) {
		const Stroke *t = s->ink.v[i];
		sbox[0] = fmin(sbox[0], t->x0), sbox[1] = fmin(sbox[1], t->y0);
		sbox[2] = fmax(sbox[2], t->x1), sbox[3] = fmax(sbox[3], t->y1);
	}
}

static int
inside(const Pt *poly, int n, Pt q)
{
	int in = 0;
	for(int i = 0, j = n - 1; i < n; j = i++)
		if((poly[i].y > q.y) != (poly[j].y > q.y) &&
		   q.x < (poly[j].x - poly[i].x) * (q.y - poly[i].y) / (poly[j].y - poly[i].y) + poly[i].x) in = !in;
	return in;
}

static void
lasso_done(void)
{
	Sheet *s = cur();
	unselect();
	sel = calloc(s->ink.n + 1, 1), sel_n = s->ink.n;
	if(!sel) { sel_n = 0; return; }
	for(int i = 0; i < s->ink.n; i++) {
		const Stroke *t = s->ink.v[i];
		int in = 0;
		for(int j = 0; j < t->n; j++) in += inside(pts, npts, t->p[j]);
		if(in * 2 > t->n) sel[i] = 1, nsel++;
	}
	if(nsel) sel_bounds();
	else unselect();
}

static void
touched(void)
{
	changed = now_s();
}

static void
sel_move(double dx, double dy)
{
	Sheet *s = cur();
	sheet_keep(s);
	for(int i = 0; i < sel_n; i++) if(sel[i]) {
		Stroke *t = stroke_moved(s->ink.v[i], (float)dx, (float)dy);
		stroke_unref(s->ink.v[i]);
		s->ink.v[i] = t;
	}
	sel_bounds();
	touched();
}

static void
cmd_copy(int cut)
{
	Sheet *s = cur();
	int n = 0;
	if(!nsel) { ui_msg(&c_dim, "nothing is selected; the lasso selects"); return; }
	ink_clear(&clip);
	for(int i = 0; i < sel_n; i++) if(sel[i]) s->ink.v[i]->ref++, ink_add(&clip, s->ink.v[i]);
	if(!cut) { ui_msg(&c_ok, "%d strokes copied", nsel); return; }
	sheet_keep(s);
	for(int i = 0; i < s->ink.n; i++)
		if(i < sel_n && sel[i]) stroke_unref(s->ink.v[i]);
		else s->ink.v[n++] = s->ink.v[i];
	s->ink.n = n;
	unselect();
	touched();
	repaint_all();
}

static void
cmd_yank(int arg)
{
	Sheet *s = cur();
	(void)arg;
	if(!clip.n) { ui_msg(&c_dim, "nothing was copied"); return; }
	unselect();
	sheet_keep(s);
	if(!(sel = calloc(s->ink.n + clip.n, 1))) return;
	for(int i = 0; i < clip.n; i++) {
		sel[s->ink.n] = 1;
		ink_add(&s->ink, stroke_moved(clip.v[i], 4, 4));
	}
	sel_n = s->ink.n, nsel = clip.n, tool = LASSO;
	sel_bounds();
	touched();
	repaint_all();
}

/* --------------------------------------------------------------- the pen */

static void
add_pt(Pt p)
{
	if(npts == ptcap) {
		Pt *n = realloc(pts, (ptcap = ptcap * 2 + 256) * sizeof *pts);
		if(!n) abort();
		pts = n;
	}
	pts[npts++] = p;
}

static unsigned ink_rgb(void) { return colours[tool == MARKER ? marker_colour : colour].rgb; }
static int ink_kind(void) { return tool == MARKER ? S_MARKER : S_PEN; }
static float ink_width(void) { return tool == MARKER ? widths[wid] * 5 : widths[wid]; }

static void
shape(Pt a, Pt b)
{
	npts = 0;
	a.p = b.p = 0.6f;
	if(tool == LINE) {
		float dx = fabsf(b.x - a.x), dy = fabsf(b.y - a.y);
		if(dy < dx * 0.05f) b.y = a.y;          /* nearly level is level */
		else if(dx < dy * 0.05f) b.x = a.x;
		add_pt(a), add_pt(b);
	} else if(tool == RECT) {
		/* the corners twice, or the curve would round them */
		Pt q[5] = { a, { b.x, a.y, a.p }, b, { a.x, b.y, a.p }, a };
		add_pt(a);
		for(int i = 1; i < 5; i++) add_pt(q[i]), add_pt(q[i]);
	} else
		for(int i = 0; i <= 72; i++) {
			double t = i * M_PI / 36;
			add_pt((Pt){ (float)((a.x + b.x) / 2 + (b.x - a.x) / 2 * cos(t)), (float)((a.y + b.y) / 2 + (b.y - a.y) / 2 * sin(t)), a.p });
		}
}

/* what the last points add to the stroke, straight into the canvas */
static void
ink_live(int from)
{
	Sheet *s = cur();
	Stroke *t = stroke_new(ink_kind(), ink_rgb(), ink_width(), pts + from, npts - from);
	cairo_t *cr = cairo_create(page);
	cairo_translate(cr, ox, oy);
	cairo_scale(cr, k, k);
	cairo_rectangle(cr, 0, 0, s->w, s->h);
	cairo_clip(cr);
	stroke_draw(cr, t, s->dark, npts - from > 2 ? npts - from - 1 : 0);
	cairo_destroy(cr);
	ui_redraw_rect(cx + ox + k * t->x0 - 2, cy + oy + k * t->y0 - 2, k * (t->x1 - t->x0) + 4, k * (t->y1 - t->y0) + 4);
	stroke_unref(t);
}

static void
rub(Pt a, Pt b)
{
	double box[4];
	Sheet *s = cur();
	if(!rubbed) {
		/* undo gets a step only when something is rubbed out */
		Ink old = { NULL, 0, 0 };
		(void)old;
		sheet_keep(s);
	}
	if(sheet_rub(s, a, b, (float)rub_r, box)) rubbed = 2, repaint(box[0], box[1], box[2], box[3]);
	else if(!rubbed) rubbed = 1;
}

static void
ring(double x, double y, int on)
{
	double r = rub_r * k + 4;
	if(hover[2]) ui_redraw_rect(hover[0] - r, hover[1] - r, 2 * r, 2 * r);
	hover[0] = x, hover[1] = y, hover[2] = on;
	if(on) ui_redraw_rect(x - r, y - r, 2 * r, 2 * r);
}

static void
begin(const Ptr *p, int with)
{
	Pt q = to_mm(p);
	Sheet *s = cur();
	at0 = last = q;
	npts = 0;
	if(with == RUBBER) {
		doing = RUB, rubbed = 0;
		unselect();
		ring(p->x, p->y, 1);
		rub(q, q);
	} else if(with == LASSO) {
		if(nsel && q.x >= sbox[0] && q.x <= sbox[2] && q.y >= sbox[1] && q.y <= sbox[3]) { doing = MOVE, mvx = mvy = 0; return; }
		doing = LASSOING;
		add_pt(q);
	} else if(q.x < 0 || q.y < 0 || q.x > s->w || q.y > s->h) return; /* beside the sheet */
	else if(with >= LINE) unselect(), doing = SHAPE;
	else unselect(), doing = INK, add_pt(q), ink_live(0);
}

static void
move(const Ptr *p)
{
	Pt q = to_mm(p);
	double g = 2 * mm;
	switch(doing) {
	case INK:
		/* half a pixel is no news, but a harder press is */
		if(hypot(q.x - last.x, q.y - last.y) * k < 0.7 && fabs(q.p - last.p) < 0.05) return;
		add_pt(q);
		ink_live(npts > 3 ? npts - 4 : 0);
		break;
	case RUB: ring(p->x, p->y, 1); rub(last, q); break;
	case SHAPE:
		for(int i = 0; i < 2; i++) {     /* the old one goes, the new one comes */
			Pt b = i ? q : last;
			ui_redraw_rect(cx + ox + k * fmin(at0.x, b.x) - g, cy + oy + k * fmin(at0.y, b.y) - g,
			               k * fabs(b.x - at0.x) + 2 * g, k * fabs(b.y - at0.y) + 2 * g);
		}
		shape(at0, q);
		break;
	case LASSOING: add_pt(q); ui_redraw_rect(cx, cy, cw, ch); break;
	case MOVE: mvx = q.x - at0.x, mvy = q.y - at0.y; ui_redraw_rect(cx, cy, cw, ch); break;
	}
	last = q;
}

static void
end(int cancel)
{
	Sheet *s = cur();
	int was = doing;
	doing = IDLE;
	switch(was) {
	case INK: case SHAPE:
		if(cancel || !npts) { repaint_all(); break; }
		if(was == SHAPE && hypot(last.x - at0.x, last.y - at0.y) < 1) { repaint_all(); break; }
		sheet_keep(s);
		{
			Stroke *t = stroke_new(was == SHAPE ? S_PEN : ink_kind(), ink_rgb(), ink_width(), pts, npts);
			ink_add(&s->ink, t);
			repaint(t->x0, t->y0, t->x1, t->y1);
		}
		touched();
		break;
	case RUB:
		if(rubbed == 1) {                /* nothing went: no step to undo */
			ink_clear(&s->undo[--s->nundo]);
		}
		touched();
		break;
	case LASSOING: if(!cancel && npts > 2) lasso_done(); ui_redraw(); break;
	case MOVE: if(!cancel && (mvx || mvy)) sel_move(mvx, mvy); mvx = mvy = 0; repaint_all(); break;
	}
	npts = 0;
}

/* ----------------------------------------------------------------- sheets */

static void
save_soon(void)
{
	if(book_dirty(&book)) book_save_later(&book);
}

static void
go(int i)
{
	Sheet *s;
	if(i < 0 || i >= book.n) return;
	if(doing) end(1);
	unselect();
	save_soon();
	book.cur = i;
	s = cur();
	(void)s;
	overview = 0;
	fit();
	ui_redraw();
}

static void
cmd_new(int after)
{
	Sheet *s = cur();
	book_new_sheet(&book, after && s ? book.cur + 1 : book.n, s);
	touched();
	go(book.cur);
}

/* past the last sheet there is another, unless the last is still empty */
static void
cmd_turn(int by)
{
	if(by > 0 && book.cur == book.n - 1) {
		if(cur() && !cur()->ink.n) ui_msg(&c_dim, "this sheet is still empty");
		else cmd_new(0);
	} else if(by < 0 && !book.cur) ui_msg(&c_dim, "the first sheet");
	else go(book.cur + by);
}

static void cmd_end(int to_last) { go(to_last ? book.n - 1 : 0); }

static void
cmd_delete(int arg)
{
	int num = cur() ? cur()->num : 0;
	(void)arg;
	if(!num) return;
	unselect();
	if(!book_delete_sheet(&book, book.cur)) { ui_msg(&c_err, "cannot delete the sheet: %s", strerror(errno)); return; }
	last_deleted = num;
	if(!book.n) book_new_sheet(&book, 0, NULL), touched();
	fit();
	ui_msg(&c_warn, "sheet deleted; undelete-sheet (C-c u) brings it back");
}

static void
cmd_undelete(int arg)
{
	(void)arg;
	if(!last_deleted || !book_undelete(&book, last_deleted, book.cur)) { ui_msg(&c_dim, "no sheet was deleted"); return; }
	last_deleted = 0;
	go(book.cur);
}

static void
cmd_undo(int redo)
{
	Sheet *s = cur();
	if(doing) end(1);
	unselect();
	if(!(redo ? sheet_redo(s) : sheet_undo(s))) { ui_msg(&c_dim, redo ? "nothing to redo" : "nothing to undo"); return; }
	touched();
	repaint_all();
}

static void
cmd_clear(int arg)
{
	Sheet *s = cur();
	(void)arg;
	unselect();
	sheet_keep(s);
	for(int i = 0; i < s->ink.n; i++) stroke_unref(s->ink.v[i]);
	s->ink.n = 0;
	touched();
	repaint_all();
}

static void
cmd_save(int arg)
{
	int bad = book_save(&book);
	(void)arg;
	if(bad) ui_msg(&c_err, "%d sheets could not be written: %s", bad, strerror(errno));
	else ui_msg(&c_ok, "saved in %s", book.dir);
}

/* ------------------------------------------------------------------ books */

static const char *
base(const char *p)
{
	const char *s = strrchr(p, '/');
	return s && s[1] ? s + 1 : p;
}

static int
use_book(const char *name)
{
	char dir[PATH_MAX];
	Book b;
	if(strchr(name, '/')) snprintf(dir, sizeof dir, "%s", name);
	else snprintf(dir, sizeof dir, "%s/%s", root, name);
	for(size_t n = strlen(dir); n > 1 && dir[n-1] == '/';) dir[--n] = 0;
	if(book.dir && book_save(&book)) { ui_msg(&c_err, "%s is not saved: %s", base(book.dir), strerror(errno)); return 0; }
	if(!book_open(&b, dir)) { ui_msg(&c_err, "%s: %s", dir, strerror(errno)); return 0; }
	unselect();
	book_close(&book);
	book = b;
	last_deleted = 0;
	if(!book.n) book_new_sheet(&book, 0, NULL);
	volatile_dir = ui_on_tmpfs(book.dir);
	fit();
	overview = 0;
	ui_redraw();
	return 1;
}

static void accept_book(const char *t) { if(*t) use_book(t); }

/* the books there are, the newest first; -1 when there is none */
static int
newest_book(char *out, size_t n)
{
	DIR *d = opendir(root);
	struct dirent *e;
	time_t best = 0;
	if(!d) return 0;
	while((e = readdir(d))) {
		char p[PATH_MAX];
		struct stat st;
		if(*e->d_name == '.') continue;
		snprintf(p, sizeof p, "%s/%s", root, e->d_name);
		if(stat(p, &st) || !S_ISDIR(st.st_mode) || st.st_mtime < best) continue;
		best = st.st_mtime;
		snprintf(out, n, "%s", e->d_name);
	}
	closedir(d);
	return best > 0;
}

static void
complete_book(const char *t, void (*add)(const char *, const char *))
{
	DIR *d = opendir(root);
	struct dirent *e;
	char today[32];
	time_t now = time(NULL);
	while(d && (e = readdir(d))) {
		char p[PATH_MAX], note[64];
		struct dirent *f;
		int n = 0;
		DIR *in;
		if(*e->d_name == '.' || !strcasestr(e->d_name, t)) continue;
		snprintf(p, sizeof p, "%s/%s", root, e->d_name);
		if(!(in = opendir(p))) continue;
		while((f = readdir(in))) { size_t l = strlen(f->d_name); n += l > 6 && !strcmp(f->d_name + l - 6, ".sheet"); }
		closedir(in);
		snprintf(note, sizeof note, "%d sheet%s", n, n == 1 ? "" : "s");
		add(e->d_name, note);
	}
	if(d) closedir(d);
	strftime(today, sizeof today, "%Y-%m-%d", localtime(&now));
	if(strstr(today, t)) {
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/%s", root, today);
		if(access(p, F_OK)) add(today, "a new book, named for today");
	}
}

/* another place for the books, from now on */
static void
accept_dir(const char *t)
{
	char *old = root, *new, name[PATH_MAX] = "notes";
	if(!*t) return;
	new = ui_path(t);
	if(!ui_mkdirs(new)) { ui_msg(&c_err, "%s: %s", new, strerror(errno)); free(new); return; }
	root = new;
	newest_book(name, sizeof name);
	if(!use_book(name)) { root = old; free(new); return; }
	free(old);
	if(!ui_dir_keep(root)) ui_msg(&c_warn, "books are in %s now, but this cannot be remembered: %s", root, strerror(errno));
	else ui_msg(volatile_dir ? &c_warn : &c_ok, "books are in %s from now on%s", root, volatile_dir ? "; it is in memory and is lost at the next boot" : "");
}

static void
cmd_dir(int arg)
{
	char p[PATH_MAX];
	(void)arg;
	snprintf(p, sizeof p, "%s/", strcmp(root, "/") ? root : "");
	ui_ask("books in", p, ui_dirs, accept_dir);
}

static void cmd_book(int arg) { (void)arg; ui_ask("book", "", complete_book, accept_book); }

/* ----------------------------------------------------------------- export */

static void
accept_export(const char *t)
{
	size_t l = strlen(t);
	int ok;
	if(!*t) return;
	if(l > 4 && !strcmp(t + l - 4, ".png")) ok = sheet_png(cur(), t, 300);
	else ok = book_pdf(&book, t, -1);
	if(ok) ui_msg(&c_ok, "wrote %s", t);
	else ui_msg(&c_err, "cannot write %s", t);
}

static void
cmd_export(int one)
{
	char p[PATH_MAX];
	if(one) snprintf(p, sizeof p, "%s/%s-%d.png", root, base(book.dir), book.cur + 1);
	else snprintf(p, sizeof p, "%s/%s.pdf", root, base(book.dir));
	ui_ask("write", p, ui_files, accept_export);
}

/* --------------------------------------------------------------- settings */

static void cmd_tool(int t) { if(doing) end(1); if(t != LASSO) unselect(); tool = t; style_open = 0; }
static void cmd_colour(int c) { if(tool == MARKER) marker_colour = c; else colour = c; }
static void cmd_width(int w) { wid = w; }

static void
cmd_wider(int by)
{
	if(tool == RUBBER) rub_r = fmax(0.5, fmin(rub_r * (by > 0 ? 1.4 : 1 / 1.4), 20)), ui_msg(&c_dim, "rubber %.1f mm", 2 * rub_r);
	else if(wid + by >= 0 && wid + by < N_WID) wid += by, ui_msg(&c_dim, "%.1f mm", ink_width());
}

static void
cmd_rule(int r)
{
	Sheet *s = cur();
	s->rule = r < 0 ? (s->rule + 1) % R_N : r;
	s->dirty = 1, s->version++;
	touched();
	repaint_all();
}

static void
cmd_dark(int arg)
{
	Sheet *s = cur();
	(void)arg;
	s->dark = !s->dark, s->dirty = 1, s->version++;
	touched();
	repaint_all();
}

/* a sheet keeps its ink when its size changes */
static void
cmd_size(int upright)
{
	Sheet *s = cur();
	s->w = 210, s->h = upright ? 297 : 148, s->dirty = 1, s->version++;
	touched();
	fit();
}

static void cmd_style(int arg) { (void)arg; style_open = !style_open; }
static void cmd_overview(int arg) { (void)arg; if(doing) end(1); unselect(); overview = !overview; over_y = 0; style_open = 0; }
static void cmd_fingers(int arg) { (void)arg; fingers_draw = !fingers_draw; ui_msg(&c_dim, fingers_draw ? "fingers draw" : "fingers turn and move the sheets"); }
static void cmd_zoom(int by) { if(!by) fit(), ui_redraw(); else zoom_at(cw / 2, ch / 2, by > 0 ? 1.25 : 0.8); }
static void cmd_goto(int n) { go(n); }
static void cmd_scroll(int by) { if(overview) over_y = fmax(0, fmin(over_y + by * ch * 0.8, over_max)); else oy -= by * ch * 0.7, fitted = 0, clamp_view(), repaint_all(); }

static void
cmd_quit(int arg)
{
	(void)arg;
	if(style_open) style_open = 0;
	else if(doing) end(1);
	else if(nsel) unselect();
	else if(overview) overview = 0;
	else ui_msg(&c_dim, "quit");
}

static void
accept_goto(const char *t)
{
	int n = atoi(t);
	if(n < 1 || n > book.n) ui_msg(&c_err, "there are %d sheets", book.n);
	else go(n - 1);
}

static void cmd_ask_goto(int arg) { (void)arg; ui_ask("sheet", "", NULL, accept_goto); }

static const Cmd cmds[] = {
	{ "tool-pen", cmd_tool, PEN, "write; the line is as wide as the pen is pressed" },
	{ "tool-marker", cmd_tool, MARKER, "colour the paper under the ink" },
	{ "tool-rubber", cmd_tool, RUBBER, "rub out with the tip; the other end of the pen always does" },
	{ "tool-line", cmd_tool, LINE, "drag a straight line" },
	{ "tool-rectangle", cmd_tool, RECT, "drag a rectangle" },
	{ "tool-ellipse", cmd_tool, ELLIPSE, "drag an ellipse" },
	{ "tool-lasso", cmd_tool, LASSO, "draw around ink to select it, drag it to move it" },
	{ "style", cmd_style, 0, "colour, width and paper" },
	{ "wider", cmd_wider, 1, "a wider pen, or rubber" },
	{ "narrower", cmd_wider, -1, "a narrower pen, or rubber" },
	{ "undo", cmd_undo, 0, "take back the last change of this sheet (200 steps)" },
	{ "redo", cmd_undo, 1, "make the change again" },
	{ "kill-region", cmd_copy, 1, "cut the selection" },
	{ "kill-ring-save", cmd_copy, 0, "copy the selection" },
	{ "yank", cmd_yank, 0, "paste it, also onto another sheet" },
	{ "clear-sheet", cmd_clear, 0, "take all ink from the sheet" },
	{ "next-sheet", cmd_turn, 1, "turn the sheet; past the last one is a new one" },
	{ "previous-sheet", cmd_turn, -1, "turn back" },
	{ "new-sheet", cmd_new, 0, "an empty sheet at the end of the book" },
	{ "insert-sheet", cmd_new, 1, "an empty sheet after this one" },
	{ "first-sheet", cmd_end, 0, "go to the first sheet" },
	{ "last-sheet", cmd_end, 1, "go to the last sheet" },
	{ "goto-sheet", cmd_ask_goto, 0, "go to a sheet by its number" },
	{ "delete-sheet", cmd_delete, 0, "take the sheet out of the book" },
	{ "undelete-sheet", cmd_undelete, 0, "put the last deleted sheet back" },
	{ "overview", cmd_overview, 0, "all sheets of the book" },
	{ "find-book", cmd_book, 0, "open another book, or start one" },
	{ "change-directory", cmd_dir, 0, "where the books are; it is remembered" },
	{ "save-buffer", cmd_save, 0, "save now; it happens by itself when the pen rests" },
	{ "export-pdf", cmd_export, 0, "the book as a PDF, or the sheet when the name ends in .png" },
	{ "export-png", cmd_export, 1, "the sheet as a picture of 300 dpi" },
	{ "paper-next", cmd_rule, -1, "plain, lines, grid, dots" },
	{ "paper-plain", cmd_rule, R_PLAIN, "a sheet without lines" },
	{ "paper-lines", cmd_rule, R_LINES, "lines, 8 mm" },
	{ "paper-grid", cmd_rule, R_GRID, "squares, 5 mm" },
	{ "paper-dots", cmd_rule, R_DOTS, "dots, 5 mm" },
	{ "paper-black", cmd_dark, 0, "black paper, or white again" },
	{ "paper-a5", cmd_size, 0, "a sheet as large as the tablet, A5 lying" },
	{ "paper-a4", cmd_size, 1, "an upright A4 sheet, to be scrolled" },
	{ "toggle-fingers", cmd_fingers, 0, "let fingers draw, for a screen without a pen" },
	{ "zoom-in", cmd_zoom, 1, "closer" },
	{ "zoom-out", cmd_zoom, -1, "farther" },
	{ "zoom-fit", cmd_zoom, 0, "the whole sheet" },
	{ "scroll-up-command", cmd_scroll, 1, "further down the sheet" },
	{ "scroll-down-command", cmd_scroll, -1, "further up the sheet" },
	{ "keyboard-quit", cmd_quit, 0, "leave the selection, the overview or a prefix" },
	{ "toggle-fullscreen", NULL, 0, "the whole screen, or a window" },
	{ "text-scale-increase", NULL, 0, "make the interface bigger" },
	{ "text-scale-decrease", NULL, 0, "make the interface smaller" },
	{ "text-scale-reset", NULL, 0, "the interface at its own size" },
	{ "describe-key", NULL, 0, "say what the next key does" },
	{ "describe-function", NULL, 0, "say what a command does" },
	{ "help", NULL, 0, "show or hide this list" },
	{ "quit", NULL, 0, "save and leave" },
	/* behind the panel of the style, not in the way of M-x */
#define C(n) { "color-" n, cmd_colour,
	C("black") 0, "ink: white on black paper" }, C("blue") 1, "ink" }, C("red") 2, "ink" }, C("green") 3, "ink" },
	C("orange") 4, "ink" }, C("violet") 5, "ink" }, C("sky") 6, "ink" }, C("yellow") 7, "ink" },
	{ "width-1", cmd_width, 0, "0.3 mm" }, { "width-2", cmd_width, 1, "0.6 mm" }, { "width-3", cmd_width, 2, "1 mm" },
	{ "width-4", cmd_width, 3, "1.8 mm" }, { "width-5", cmd_width, 4, "3.5 mm" },
	{ NULL, NULL, 0, NULL }
};

static const Key keys[] = {
	{ "p", "tool-pen" }, { "m", "tool-marker" }, { "e", "tool-rubber" }, { "l", "tool-line" }, { "r", "tool-rectangle" },
	{ "o", "tool-ellipse" }, { "v", "tool-lasso" }, { "c", "style" }, { "]", "wider" }, { "[", "narrower" },
	{ "1", "width-1" }, { "2", "width-2" }, { "3", "width-3" }, { "4", "width-4" }, { "5", "width-5" },
	{ "C-/", "undo" }, { "C-_", "undo" }, { "C-x u", "undo" }, { "C-z", "undo" }, { "C-?", "redo" },
	{ "C-w", "kill-region" }, { "<delete>", "kill-region" }, { "M-w", "kill-ring-save" }, { "C-y", "yank" },
	{ "<right>", "next-sheet" }, { "<next>", "next-sheet" }, { "M-n", "next-sheet" }, { "SPC", "next-sheet" }, { "C-x ]", "next-sheet" },
	{ "<left>", "previous-sheet" }, { "<prior>", "previous-sheet" }, { "M-p", "previous-sheet" }, { "C-x [", "previous-sheet" },
	{ "n", "new-sheet" }, { "C-c n", "new-sheet" }, { "C-c i", "insert-sheet" }, { "M-<", "first-sheet" }, { "M->", "last-sheet" },
	{ "g", "goto-sheet" }, { "C-c C-k", "delete-sheet" }, { "C-c u", "undelete-sheet" }, { "TAB", "overview" }, { "C-x C-b", "overview" },
	{ "C-x C-f", "find-book" }, { "C-x b", "find-book" }, { "C-x d", "change-directory" }, { "C-x C-s", "save-buffer" }, { "C-x C-w", "export-pdf" }, { "C-c p", "export-png" },
	{ "C-c g", "paper-next" }, { "C-c b", "paper-black" }, { "C-c f", "toggle-fingers" },
	{ "+", "zoom-in" }, { "=", "zoom-in" }, { "-", "zoom-out" }, { "0", "zoom-fit" }, { "C-l", "zoom-fit" },
	{ "C-v", "scroll-up-command" }, { "<down>", "scroll-up-command" }, { "M-v", "scroll-down-command" }, { "<up>", "scroll-down-command" },
	{ "C-g", "keyboard-quit" }, { "ESC", "keyboard-quit" }, { "<f11>", "toggle-fullscreen" },
	{ "C-x C-=", "text-scale-increase" }, { "C-x C-+", "text-scale-increase" }, { "C-x C--", "text-scale-decrease" }, { "C-x C-0", "text-scale-reset" },
	{ "M-x", "execute-extended-command" }, { "<f1>", "help" }, { "C-h b", "help" }, { "C-h ?", "help" },
	{ "C-h k", "describe-key" }, { "C-h f", "describe-function" }, { "C-x C-c", "quit" },
	{ NULL, NULL }
};

static const char *const hints[] = {
	"pen: the harder, the wider - its other end rubs out - its side button moves the sheet",
	"fingers: swipe sideways turns the sheet, past the last one is a new one - two fingers zoom and move",
	"a hand that rests on the glass while the pen is near does nothing",
	"books are directories, and every sheet is a file that is saved when the pen rests",
	NULL
};

/* ------------------------------------------------------------------ icons */

#define M(x, y) cairo_move_to(cr, x, y)
#define L(x, y) cairo_line_to(cr, x, y)
static void ic_pen(cairo_t *cr) { M(5, 19); L(6.5, 14); L(16, 4.5); L(19.5, 8); L(10, 17.5); L(5, 19); M(13.5, 7); L(17, 10.5); }
static void ic_marker(cairo_t *cr) { M(8, 13); L(15, 4.5); L(19.5, 8.5); L(11.5, 16); L(8, 13); L(6, 17); L(8, 18); L(11.5, 16); M(4, 20.3); L(20, 20.3); }
static void ic_rubber(cairo_t *cr) { M(9, 19); L(4.5, 14.5); L(14, 5); L(19.5, 10.5); L(11, 19); L(9, 19); M(9, 10); L(14.5, 15.5); M(9, 19); L(20, 19); }
static void ic_line(cairo_t *cr) { M(5, 19); L(19, 5); }
static void ic_rect(cairo_t *cr) { cairo_rectangle(cr, 4.5, 6, 15, 12); }
static void ic_ell(cairo_t *cr) { cairo_save(cr); cairo_translate(cr, 12, 12); cairo_scale(cr, 8, 6); cairo_new_sub_path(cr); cairo_arc(cr, 0, 0, 1, 0, 2 * M_PI); cairo_restore(cr); }
static void ic_lasso(cairo_t *cr) { M(9, 15.5); cairo_curve_to(cr, 2, 13, 3, 5, 12, 5); cairo_curve_to(cr, 21, 5, 22, 14, 12, 15); cairo_curve_to(cr, 9, 15.5, 7, 17, 10, 17.5); cairo_curve_to(cr, 12, 18, 10, 20, 7.5, 20.5); }
static void ic_undo(cairo_t *cr) { M(8.5, 5); L(4.5, 9); L(8.5, 13); M(4.5, 9); L(14, 9); cairo_curve_to(cr, 21, 9, 21, 19, 14, 19); L(9, 19); }
static void ic_redo(cairo_t *cr) { M(15.5, 5); L(19.5, 9); L(15.5, 13); M(19.5, 9); L(10, 9); cairo_curve_to(cr, 3, 9, 3, 19, 10, 19); L(15, 19); }
static void ic_prev(cairo_t *cr) { M(15, 5); L(8, 12); L(15, 19); }
static void ic_next(cairo_t *cr) { M(9, 5); L(16, 12); L(9, 19); }
static void ic_new(cairo_t *cr) { M(18.5, 12); L(18.5, 4); L(5, 4); L(5, 20); L(12, 20); M(17.5, 15.5); L(17.5, 21); M(14.8, 18.2); L(20.3, 18.2); }
static void ic_over(cairo_t *cr) { for(int i = 0; i < 4; i++) cairo_rectangle(cr, i & 1 ? 13.5 : 4.5, i & 2 ? 13.5 : 4.5, 6, 6); }
static void ic_copy(cairo_t *cr) { cairo_rectangle(cr, 4, 4, 11, 11); M(18.5, 9); L(20, 9); L(20, 20); L(9, 20); L(9, 18.5); }
static void ic_trash(cairo_t *cr) { M(4.5, 7); L(19.5, 7); M(9, 7); L(9, 4.5); L(15, 4.5); L(15, 7); M(6.5, 7); L(7.5, 20); L(16.5, 20); L(17.5, 7); M(10.2, 11); L(10.2, 16.5); M(13.8, 11); L(13.8, 16.5); }
static void ic_paste(cairo_t *cr) { M(8, 5.5); L(5, 5.5); L(5, 20); L(19, 20); L(19, 5.5); L(16, 5.5); cairo_rectangle(cr, 8.5, 3.5, 7, 4); M(12, 11); L(12, 17); M(9, 14); L(15, 14); }
static void ic_folder(cairo_t *cr) { M(3.5, 18.5); L(3.5, 5.5); L(9.5, 5.5); L(11.5, 8); L(20.5, 8); L(20.5, 18.5); L(3.5, 18.5); M(3.5, 11); L(20.5, 11); }
static void ic_qalam(cairo_t *cr) { M(20.3, 3.7); L(9.5, 11); L(7.3, 16.2); L(12.6, 14.2); L(20.3, 3.7); M(7.3, 16.2); L(9.8, 13.6); M(3.8, 20.2); cairo_curve_to(cr, 8, 17.6, 12, 22, 20, 18.6); }

/* ------------------------------------------------------------------- draw */

static double
draw_tools(cairo_t *cr, double y, double h)
{
	static const struct { IconFn fn; const Color *c; const char *cmd; int tool; } t[] = {
		{ ic_pen, &c_accent, "tool-pen", PEN }, { ic_marker, &c_accent, "tool-marker", MARKER }, { ic_rubber, &c_accent, "tool-rubber", RUBBER },
		{ ic_line, &c_ok, "tool-line", LINE }, { ic_rect, &c_ok, "tool-rectangle", RECT }, { ic_ell, &c_ok, "tool-ellipse", ELLIPSE },
		{ ic_lasso, &c_magenta, "tool-lasso", LASSO }, { NULL, NULL, "style", -1 },
		{ ic_undo, &c_warn, "undo", -1 }, { ic_redo, &c_warn, "redo", -1 },
		{ ic_over, &c_fg, "overview", -2 }, { ic_prev, &c_fg, "previous-sheet", -1 }, { ic_next, &c_fg, "next-sheet", -1 }, { ic_new, &c_ok, "new-sheet", -1 },
		{ ic_folder, &c_dim, "change-directory", -1 },
	};
	int n = sizeof t / sizeof *t, rows = (int)fmax(1, floor(h / touch)), cols = (n + rows - 1) / rows;
	for(int i = 0; i < n; i++) {
		double bx = (i / rows) * touch, by = y + (i % rows) * touch;
		if(t[i].fn) button(cr, bx, by, touch, t[i].fn, t[i].c, t[i].tool == tool || (t[i].tool == -2 && overview), t[i].cmd);
		else {
			/* the ink itself, as wide as it writes */
			unsigned c = ink_rgb();
			Color v = { (c >> 16 & 255) / 255.0, (c >> 8 & 255) / 255.0, (c & 255) / 255.0, 1 };
			double r = fmax(1.5, fmin(ink_width() * mm / 2, touch * 0.22));
			hit(bx, by, touch, touch, "style", NULL);
			if(!ui_visible(cr, bx, by, touch, touch)) continue;
			if(style_open || hit_is_down(bx, by)) fill_rect(cr, bx + lw, by + lw, touch - 2 * lw, touch - 2 * lw, &c_hdr_sel);
			cairo_arc(cr, bx + touch / 2, by + touch / 2, touch * 0.3, 0, 2 * M_PI);
			set_color(cr, cur()->dark ? &c_bg2 : &c_fg), cairo_fill_preserve(cr);
			set_color(cr, &c_magenta), cairo_set_line_width(cr, lw), cairo_stroke(cr);
			if(!c && cur()->dark) v = c_fg;
			cairo_arc(cr, bx + touch / 2, by + touch / 2, r, 0, 2 * M_PI);
			set_color(cr, &v), cairo_fill(cr);
		}
	}
	fill_rect(cr, cols * touch, y, lw, h, &c_grid);
	return cols * touch + lw;
}

static void
text_button(cairo_t *cr, const char *s, double x, double y, double w, double h, int on, const char *cmd)
{
	hit(x, y, w, h, cmd, NULL);
	fill_rect(cr, x + lw, y + lw, w - 2 * lw, h - 2 * lw, on || hit_is_down(x, y) ? &c_hdr_sel : &c_bg2);
	if(on) outline(cr, x + lw, y + lw, w - 2 * lw, h - 2 * lw, lw, &c_accent);
	draw_centred(cr, s, x, y, w, h, on ? &c_accent : &c_text);
}

static void
draw_style(cairo_t *cr, double x, double y)
{
	double w = N_COL * touch, h = 5 * touch + 3 * pad, bw;
	Sheet *s = cur();
	static const char *const rc[] = { "paper-plain", "paper-lines", "paper-grid", "paper-dots" };
	hit(x, y, w + 2 * pad, h, "none", NULL);
	fill_rect(cr, x, y, w + 2 * pad, h, &c_bg);
	outline(cr, x, y, w + 2 * pad, h, lw, &c_accent);
	x += pad, y += pad;
	for(int i = 0; i < N_COL; i++) {
		char cmd[32];
		unsigned c = colours[i].rgb;
		Color v = { (c >> 16 & 255) / 255.0, (c >> 8 & 255) / 255.0, (c & 255) / 255.0, 1 };
		int on = i == (tool == MARKER ? marker_colour : colour);
		snprintf(cmd, sizeof cmd, "color-%s", colours[i].name);
		hit(x + i * touch, y, touch, touch, cmd, NULL);
		cairo_arc(cr, x + (i + 0.5) * touch, y + touch / 2, touch * 0.32, 0, 2 * M_PI);
		set_color(cr, !c && s->dark ? &c_fg : &v), cairo_fill_preserve(cr);
		set_color(cr, on ? &c_accent : &c_dim), cairo_set_line_width(cr, on ? 3 * lw : lw), cairo_stroke(cr);
	}
	y += touch + pad / 2;
	bw = w / N_WID;
	for(int i = 0; i < N_WID; i++) {
		char cmd[16];
		double r = widths[i] * (tool == MARKER ? 5 : 1) * mm / 2;
		snprintf(cmd, sizeof cmd, "width-%d", i + 1);
		hit(x + i * bw, y, bw, touch, cmd, NULL);
		if(i == wid) fill_rect(cr, x + i * bw + lw, y + lw, bw - 2 * lw, touch - 2 * lw, &c_hdr_sel), outline(cr, x + i * bw + lw, y + lw, bw - 2 * lw, touch - 2 * lw, lw, &c_accent);
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		cairo_set_line_width(cr, fmax(1, fmin(2 * r, touch * 0.7)));
		set_color(cr, &c_fg);
		cairo_move_to(cr, x + (i + 0.3) * bw, y + touch * 0.5), cairo_line_to(cr, x + (i + 0.7) * bw, y + touch * 0.5);
		cairo_stroke(cr);
	}
	y += touch + pad / 2;
	for(int i = 0; i < R_N; i++) text_button(cr, rule_names[i], x + i * w / 4, y, w / 4, touch, s->rule == i, rc[i]);
	y += touch;
	text_button(cr, "A5", x, y, w / 4, touch, s->h < s->w, "paper-a5");
	text_button(cr, "A4", x + w / 4, y, w / 4, touch, s->h > s->w, "paper-a4");
	text_button(cr, "black paper", x + w / 2, y, w / 2, touch, s->dark, "paper-black");
	y += touch;
	text_button(cr, "fingers draw", x, y, w / 2, touch, fingers_draw, "toggle-fingers");
	text_button(cr, "clear sheet", x + w / 2, y, w / 2, touch, 0, "clear-sheet");
}

/* ------------------------------------------------------------ the overview */

typedef struct { int num; unsigned version; int w; cairo_surface_t *s; } Thumb;
static Thumb *thumbs;
static int nthumbs;

static cairo_surface_t *
thumb(int i, int w, int h)
{
	Sheet *s = book_sheet(&book, i);
	Thumb *t;
	cairo_t *cr;
	if(i >= nthumbs) {
		thumbs = realloc(thumbs, (i + 16) * sizeof *thumbs);
		if(!thumbs) abort();
		memset(thumbs + nthumbs, 0, (i + 16 - nthumbs) * sizeof *thumbs);
		nthumbs = i + 16;
	}
	t = &thumbs[i];
	if(t->s && t->num == s->num && t->version == s->version && t->w == w) return t->s;
	if(t->s) cairo_surface_destroy(t->s);
	t->num = s->num, t->version = s->version, t->w = w;
	t->s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
	cr = cairo_create(t->s);
	cairo_scale(cr, w / s->w, h / s->h);
	paper_draw(cr, s);
	ink_draw(cr, s);
	cairo_destroy(cr);
	return t->s;
}

static void
drop_thumbs(void)
{
	for(int i = 0; i < nthumbs; i++) if(thumbs[i].s) cairo_surface_destroy(thumbs[i].s);
	free(thumbs);
	thumbs = NULL, nthumbs = 0;
}

static void
draw_overview(cairo_t *cr)
{
	int cols = (int)fmax(2, floor(cw / (48 * mm)));
	double g = 3 * mm, tw = floor((cw - (cols + 1) * g) / cols), th = floor(tw * 148 / 210), rh = th + row_h + g;
	int rows = (book.n + 1 + cols - 1) / cols;
	static const char *shown;
	if(shown != book.dir) drop_thumbs(), shown = book.dir;
	over_max = fmax(0, rows * rh + g - ch);
	over_y = fmin(over_y, over_max);
	cairo_save(cr);
	cairo_rectangle(cr, cx, cy, cw, ch);
	cairo_clip(cr);
	for(int i = 0; i <= book.n; i++) {
		double x = cx + g + (i % cols) * (tw + g), y = cy + g + (i / cols) * rh - over_y;
		char lab[48];
		if(y > cy + ch || y + rh < cy) continue;
		if(i == book.n) {
			hit(x, y, tw, th, "new-sheet", NULL);
			outline(cr, x, y, tw, th, lw, &c_dim);
			draw_icon(cr, ic_new, x + (tw - touch) / 2, y + (th - touch) / 2, touch, &c_ok);
			draw_text(cr, "new sheet", x, y + th, tw, &c_dim);
			continue;
		}
		{
			Sheet *s = book_sheet(&book, i);
			double kk = fmin(tw / s->w, th / s->h), w = floor(kk * s->w), h = floor(kk * s->h), ax = x + floor((tw - w) / 2);
			cairo_set_source_surface(cr, thumb(i, (int)w, (int)h), ax, y);
			cairo_paint(cr);
			outline(cr, ax - 2 * lw, y - 2 * lw, w + 4 * lw, h + 4 * lw, 2 * lw, i == book.cur ? &c_accent : &c_grid);
		}
		snprintf(lab, sizeof lab, "%02d", i + 1);
		draw_text(cr, lab, x, y + th, tw, i == book.cur ? &c_accent : &c_dim);
		snprintf(lab, sizeof lab, "%d", i);
		hit(x, y, tw, th, "open-sheet", lab);
	}
	cairo_restore(cr);
}

static void
draw(cairo_t *cr, double w, double h)
{
	Sheet *s = cur();
	char right[128], state[64];
	double tw = draw_tools(cr, bar_h, h - 2 * bar_h);

	if(cx != tw || cy != bar_h || cw != w - tw || ch != h - 2 * bar_h) {
		cx = tw, cy = bar_h, cw = w - tw, ch = h - 2 * bar_h;
		if(page) cairo_surface_destroy(page);
		page = cairo_image_surface_create(CAIRO_FORMAT_RGB24, (int)fmax(1, cw), (int)fmax(1, ch));
		if(fitted) fit();
		page_ok = 0;
	}
	if(overview) draw_overview(cr);
	else {
		if(!page_ok && doing != PINCH) page_ok = 1, repaint(-ox / k, -oy / k, (cw - ox) / k, (ch - oy) / k);
		cairo_save(cr);
		cairo_rectangle(cr, cx, cy, cw, ch);
		cairo_clip(cr);
		cairo_translate(cr, cx, cy);
		if(doing == PINCH) {
			/* the picture there is, until the fingers rest */
			double f = k / pinch_k;
			cairo_save(cr);
			cairo_translate(cr, ox - pinch_ox * f, oy - pinch_oy * f);
			cairo_scale(cr, f, f);
			cairo_set_source_surface(cr, page, 0, 0);
			cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_FAST);
			cairo_paint(cr);
			cairo_restore(cr);
		} else {
			cairo_set_source_surface(cr, page, 0, 0);
			cairo_paint(cr);
		}
		cairo_translate(cr, ox, oy);
		cairo_scale(cr, k, k);
		if(doing == SHAPE && npts) {
			Stroke *t = stroke_new(S_PEN, ink_rgb(), ink_width(), pts, npts);
			stroke_draw(cr, t, s->dark, 0);
			stroke_unref(t);
		}
		cairo_set_line_width(cr, 1.5 * lw / k);
		set_color(cr, &c_accent);
		if(doing == LASSOING && npts) {
			cairo_move_to(cr, pts[0].x, pts[0].y);
			for(int i = 1; i < npts; i++) cairo_line_to(cr, pts[i].x, pts[i].y);
			cairo_stroke(cr);
		}
		if(nsel) {
			double d[2] = { 5 * lw / k, 4 * lw / k };
			if(doing == MOVE) {
				cairo_save(cr);
				cairo_translate(cr, mvx, mvy);
				for(int i = 0; i < sel_n; i++) if(sel[i]) stroke_draw(cr, s->ink.v[i], s->dark, 0);
				cairo_restore(cr);
			}
			set_color(cr, &c_accent);
			cairo_set_dash(cr, d, 2, 0);
			cairo_rectangle(cr, sbox[0] + mvx, sbox[1] + mvy, sbox[2] - sbox[0], sbox[3] - sbox[1]);
			cairo_stroke(cr);
			cairo_set_dash(cr, NULL, 0, 0);
		}
		cairo_restore(cr);
		if(hover[2]) {
			cairo_arc(cr, hover[0], hover[1], rub_r * k, 0, 2 * M_PI);
			set_color(cr, &c_err), cairo_set_line_width(cr, lw), cairo_stroke(cr);
		}
		if(tool == LASSO) {
			double x = cx + cw - 3 * touch - 2 * pad, y = cy + 2 * pad;
			fill_rect(cr, x, y, 3 * touch, touch, &c_bg);
			outline(cr, x, y, 3 * touch, touch, lw, &c_grid);
			button(cr, x, y, touch, ic_copy, nsel ? &c_accent : &c_dim, 0, "kill-ring-save");
			button(cr, x + touch, y, touch, ic_paste, clip.n ? &c_accent : &c_dim, 0, "yank");
			button(cr, x + 2 * touch, y, touch, ic_trash, nsel ? &c_err : &c_dim, 0, "kill-region");
		}
		if(style_open) draw_style(cr, cx + pad, cy + 2 * pad);
	}
	hit(4 * bar_h, 0, w * 0.4, bar_h * 1.2, "find-book", NULL);
	snprintf(right, sizeof right, "%s  %.0f%%", volatile_dir ? "in memory only, lost at the next boot" : "", 100 * k / mm);
	snprintf(state, sizeof state, "sheet %d/%d", book.cur + 1, book.n);
	top_bar(cr, w, base(book.dir), book_dirty(&book), state, right);
	snprintf(right, sizeof right, "%s  %gx%g mm  %.1f mm", rule_names[s->rule], s->w, s->h, tool == RUBBER ? 2 * rub_r : ink_width());
	bottom_bar(cr, h - bar_h, w, overview ? "overview" : nsel ? "selected" : tool_names[tool], right);
}

/* ---------------------------------------------------------------- pointer */

static void
fingers(const Ptr *p)
{
	int i;
	for(i = 0; i < nfing && fing[i].id != p->id; i++) {}
	if(p->type == P_DOWN) {
		if(nfing == 2 || doing == INK || doing == RUB || doing == SHAPE || doing == LASSOING || doing == MOVE) return;
		if(p->t - pen_t < 0.7 && p->t >= pen_t - 0.1) return;      /* the hand that holds the pen */
		fing[nfing].id = p->id, fing[nfing].x = p->x, fing[nfing].y = p->y, nfing++;
		if(nfing == 1) doing = SWIPE, px0 = p->x, py0 = p->y, pinch_ox = ox, pinch_oy = oy;
		else if(!overview) {
			doing = PINCH;
			if(!page_ok) page_ok = 1, repaint(-ox / k, -oy / k, (cw - ox) / k, (ch - oy) / k);
			pinch_d = fmax(20, hypot(fing[0].x - fing[1].x, fing[0].y - fing[1].y));
			pinch_k = k, pinch_ox = ox, pinch_oy = oy;
			pinch_x = (fing[0].x + fing[1].x) / 2 - cx, pinch_y = (fing[0].y + fing[1].y) / 2 - cy;
		}
		return;
	}
	if(i == nfing) return;
	fing[i].x = p->x, fing[i].y = p->y;
	if(p->type == P_MOVE) {
		if(overview) {
			over_y = fmax(0, fmin(over_y - (p->y - py0), over_max)), py0 = p->y;
			ui_redraw();
		} else if(doing == PINCH && nfing == 2) {
			double mx = (fing[0].x + fing[1].x) / 2 - cx, my = (fing[0].y + fing[1].y) / 2 - cy;
			k = fmax(mm / 6, fmin(pinch_k * hypot(fing[0].x - fing[1].x, fing[0].y - fing[1].y) / pinch_d, mm * 12));
			ox = mx - (pinch_x - pinch_ox) * k / pinch_k, oy = my - (pinch_y - pinch_oy) * k / pinch_k;
			fitted = 0;
			clamp_view();
			ui_redraw();
		} else if(doing == SWIPE && (!fitted || cur()->h * k > ch)) {
			/* a sheet larger than the screen follows the finger */
			ox = !fitted ? pinch_ox + p->x - px0 : ox, oy = pinch_oy + p->y - py0;
			clamp_view();
			repaint_all();
		}
		return;
	}
	memmove(&fing[i], &fing[i+1], (nfing - i - 1) * sizeof *fing), nfing--;
	if(doing == PINCH) doing = PAN, repaint_all();       /* until the other finger goes too */
	else if(doing == SWIPE && !overview && fitted && p->type == P_UP
	        && fabs(p->x - px0) > 15 * mm && fabs(p->x - px0) > 1.5 * fabs(p->y - py0)) {
		doing = IDLE;
		cmd_turn(p->x < px0 ? 1 : -1);
	}
	if(!nfing) doing = IDLE;
}

static void
pointer(const Ptr *p)
{
	int pen = p->tool == T_PEN || p->tool == T_ERASER;
	if(pen) {
		pen_t = p->t;
		if(doing == SWIPE || doing == PINCH || doing == PAN) nfing = 0, doing = IDLE, page_ok = 0; /* it was a palm */
	}
	if(p->type != P_WHEEL) ui_cursor(!pen);
	if(style_open && p->type == P_DOWN) { style_open = 0; ui_redraw(); return; }
	if(p->tool == T_TOUCH && !(fingers_draw && !overview)) { fingers(p); return; }
	if(overview) {
		if(p->type == P_WHEEL) over_y = fmax(0, fmin(over_y + p->button * touch, over_max)), ui_redraw();
		else if(p->type == P_DOWN) doing = SCROLL, py0 = p->y;
		else if(p->type == P_MOVE && doing == SCROLL) over_y = fmax(0, fmin(over_y - (p->y - py0), over_max)), py0 = p->y, ui_redraw();
		else if(p->type == P_UP) doing = IDLE;
		return;
	}
	switch(p->type) {
	case P_WHEEL:
		if(p->ctrl) zoom_at(p->x - cx, p->y - cy, p->button < 0 ? 1.15 : 1 / 1.15);
		else if(cur()->h * k > ch) oy -= p->button * 10 * mm, fitted = 0, clamp_view(), repaint_all();
		else cmd_turn(p->button > 0 && book.cur == book.n - 1 ? 0 : p->button);
		break;
	case P_DOWN:
		if(doing || p->x < cx || p->y < cy || p->x > cx + cw || p->y > cy + ch) return;
		do_id = p->id;
		if(p->button != 1) { doing = PAN, px0 = p->x, py0 = p->y; return; }
		begin(p, p->tool == T_ERASER ? RUBBER : tool);
		break;
	case P_MOVE:
		if(p->id != do_id) return;
		if(doing == PAN) ox += p->x - px0, oy += p->y - py0, px0 = p->x, py0 = p->y, fitted = 0, clamp_view(), repaint_all();
		else if(doing) move(p);
		break;
	case P_UP: case P_CANCEL:
		if(p->id != do_id) return;
		if(doing == PAN) doing = IDLE;
		else if(doing) end(p->type == P_CANCEL);
		ring(p->x, p->y, 0);
		break;
	case P_HOVER:
		if(p->tool == T_ERASER || tool == RUBBER) ring(p->x, p->y, p->x > cx);
		else if(hover[2]) ring(p->x, p->y, 0);
		break;
	}
}

static void
tick(void)
{
	static double tried;
	static int star;
	double t = now_s();
	if(book_save_failed()) ui_msg(&c_err, "cannot write to %s; it is tried again", book.dir), tried = t;
	if(hover[2] && !doing && t - pen_t > 2) ring(0, 0, 0);
	if(!doing && book_dirty(&book) && t - changed > 1.5 && t - tried > 5) book_save_later(&book);
	if(star != book_dirty(&book)) star = !star, ui_redraw_rect(0, 0, cx + cw, bar_h);
}

static void
finish(void)
{
	if(doing) end(0);
	if(book_save(&book)) fprintf(stderr, "qalam: %s could not be written: %s\n", book.dir, strerror(errno));
}

/* the overview opens a sheet by number, which M-x need not know */
static void accept_open(const char *t) { cmd_goto(atoi(t)); }
static void cmd_open_sheet(int arg) { (void)arg; ui_ask("sheet", "", NULL, accept_open); }
static void cmd_none(int arg) { (void)arg; }

static Cmd all[sizeof cmds / sizeof *cmds + 2];
static UiApp me = { "qalam", "qalam", VERSION, all, keys, hints, ic_qalam, draw, pointer, tick, NULL, finish };

/* -------------------------------------------------------------- self test */

static int failed;
#define CHECK(c) do { if(!(c)) printf("FAILED line %d: %s\n", __LINE__, #c), failed++; } while(0)

static void
feed(int type, int t, double x_mm, double y_mm, double pr)
{
	static double clock_ = 100;
	Ptr p = { .type = type, .tool = t, .id = t == T_TOUCH ? 7 : -1, .button = 1, .x = cx + ox + k * x_mm, .y = cy + oy + k * y_mm, .pressure = pr, .t = clock_ += 0.005 };
	ui_feed(&p);
}

static double
dark_width(double x_mm)       /* of the ink across x, in pixels of the canvas */
{
	unsigned char *d = cairo_image_surface_get_data(page);
	int st = cairo_image_surface_get_stride(page), h = cairo_image_surface_get_height(page), x = (int)(ox + k * x_mm);
	double n = 0;
	for(int y = 0; y < h; y++) {
		int v = d[y * st + x * 4 + 1];
		if(y > oy + 2 && y < oy + k * cur()->h - 2) n += (255 - v) / 255.0;
	}
	return n;
}

static int
selftest(void)
{
	char dir[] = "/tmp/qalam-test-XXXXXX", f[PATH_MAX], cmd[PATH_MAX + 32];
	double thin, thick;
	Book b;
	struct stat st;
	if(!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
	root = dir;
	CHECK(use_book("one"));
	ui_shot("/dev/null", 1920, 1280);
	/* pressure makes the line wider */
	for(int i = 0; i <= 100; i++) feed(i ? P_MOVE : P_DOWN, T_PEN, 20 + i, 30, 0.1 + 0.9 * i / 100);
	feed(P_UP, T_PEN, 120, 30, 0);
	CHECK(cur()->ink.n == 1);
	thin = dark_width(25), thick = dark_width(115);
	CHECK(thin > 0.5 && thick > 2 * thin);
	/* a hand beside the pen does nothing, a finger later turns to a new sheet */
	feed(P_DOWN, T_TOUCH, 150, 100, 0.5), feed(P_MOVE, T_TOUCH, 50, 100, 0.5), feed(P_UP, T_TOUCH, 50, 100, 0.5);
	CHECK(book.n == 1 && doing == IDLE);
	for(int i = 0; i < 250; i++) feed(P_HOVER, T_MOUSE, 0, 0, 0);
	feed(P_DOWN, T_TOUCH, 150, 100, 0.5), feed(P_MOVE, T_TOUCH, 50, 100, 0.5), feed(P_UP, T_TOUCH, 50, 100, 0.5);
	CHECK(book.n == 2 && book.cur == 1);
	cmd_turn(-1);
	CHECK(book.cur == 0);
	ui_shot("/dev/null", 1920, 1280);
	/* the other end of the pen cuts the line in two, and undo heals it */
	feed(P_DOWN, T_ERASER, 70, 25, 0.5), feed(P_MOVE, T_ERASER, 70, 35, 0.5), feed(P_UP, T_ERASER, 70, 35, 0);
	CHECK(cur()->ink.n == 2 && tool == PEN);
	CHECK(dark_width(70) < 0.05 && dark_width(60) > 1);
	ui_command("undo");
	CHECK(cur()->ink.n == 1);
	ui_command("redo");
	CHECK(cur()->ink.n == 2);
	/* rubbing where nothing is leaves no step */
	{ int u = cur()->nundo; feed(P_DOWN, T_ERASER, 70, 90, 0.5), feed(P_UP, T_ERASER, 70, 90, 0); CHECK(cur()->nundo == u); }
	/* marker, shapes, a dot */
	ui_command("tool-marker");
	feed(P_DOWN, T_PEN, 20, 60, 0.5), feed(P_MOVE, T_PEN, 90, 60, 0.5), feed(P_UP, T_PEN, 90, 60, 0);
	ui_command("tool-ellipse");
	feed(P_DOWN, T_PEN, 100, 50, 0.5), feed(P_MOVE, T_PEN, 130, 80, 0.5), feed(P_UP, T_PEN, 130, 80, 0);
	ui_command("tool-pen");
	feed(P_DOWN, T_PEN, 40, 90, 0.5), feed(P_UP, T_PEN, 40, 90, 0);
	CHECK(cur()->ink.n == 5);
	/* lasso the dot, move it, copy it to the other sheet */
	ui_command("tool-lasso");
	feed(P_DOWN, T_PEN, 35, 85, 0.5), feed(P_MOVE, T_PEN, 45, 85, 0.5), feed(P_MOVE, T_PEN, 45, 95, 0.5), feed(P_MOVE, T_PEN, 35, 95, 0.5), feed(P_UP, T_PEN, 35, 90, 0);
	CHECK(nsel == 1);
	feed(P_DOWN, T_PEN, 40, 90, 0.5), feed(P_MOVE, T_PEN, 50, 100, 0.5), feed(P_UP, T_PEN, 50, 100, 0);
	CHECK(fabs(cur()->ink.v[4]->p[0].x - 50) < 0.1);
	ui_command("kill-ring-save"), ui_command("next-sheet"), ui_command("yank");
	CHECK(book.cur == 1 && cur()->ink.n == 1);
	/* everything is there after reading it back */
	CHECK(book_save(&book) == 0 && !book_dirty(&book));
	snprintf(f, sizeof f, "%s/one", dir);
	CHECK(book_open(&b, f) && b.n == 2);
	{
		Sheet *s = book_sheet(&b, 0), *o = book_sheet(&book, 0);
		CHECK(s->ink.n == 5 && !s->dirty);
		for(int i = 0; i < s->ink.n && i < o->ink.n; i++) {
			CHECK(s->ink.v[i]->n == o->ink.v[i]->n && s->ink.v[i]->rgb == o->ink.v[i]->rgb && s->ink.v[i]->kind == o->ink.v[i]->kind);
			CHECK(fabsf(s->ink.v[i]->p[0].x - o->ink.v[i]->p[0].x) < 0.006f);
		}
	}
	book_close(&b);
	/* insert, delete, undelete keep the order */
	{
		int first = book_sheet(&book, 0)->num;
		go(0), ui_command("insert-sheet");
		CHECK(book.n == 3 && book.cur == 1);
		go(0), ui_command("delete-sheet");
		CHECK(book.n == 2);
		ui_command("undelete-sheet");
		CHECK(book.n == 3 && book_sheet(&book, 0)->num == first && cur()->ink.n == 5);
		book_save(&book);
		CHECK(book_open(&b, f) && b.n == 3 && b.v[0]->num == first && b.v[1]->num == 3);
		book_close(&b);
	}
	/* a torn file is kept, and what is whole of it is read */
	snprintf(f, sizeof f, "%s/one/0002.sheet", dir);
	{ FILE *t = fopen(f, "a"); CHECK(t != NULL); if(t) fputs("pen 000000 0.6 9 100 100 5\n", t), fclose(t); }
	snprintf(f, sizeof f, "%s/one", dir);
	fflush(stderr);
	CHECK(book_open(&b, f));
	for(int i = 0; i < b.n; i++) if(b.v[i]->num == 2) CHECK(book_sheet(&b, i)->ink.n == 1);
	book_close(&b);
	snprintf(f, sizeof f, "%s/one/0002.damaged", dir);
	CHECK(!stat(f, &st));
	/* the thread that saves */
	go(0), ui_command("tool-pen");
	feed(P_DOWN, T_PEN, 40, 120, 0.5), feed(P_UP, T_PEN, 40, 120, 0);
	CHECK(book_save_later(&book) == 1);
	for(int i = 0; i < 300 && book_dirty(&book); i++) usleep(10000), book_save_later(&book);
	CHECK(!book_dirty(&book) && !book_save_failed());
	snprintf(f, sizeof f, "%s/a.pdf", dir);
	CHECK(book_pdf(&book, f, -1) && !stat(f, &st) && st.st_size > 1000);
	snprintf(f, sizeof f, "%s/a.png", dir);
	CHECK(sheet_png(cur(), f, 100) && !stat(f, &st) && st.st_size > 1000);
	ui_command("overview");
	ui_shot("/dev/null", 1920, 1280);
	/* another directory and back; what is chosen is remembered */
	{
		char two[PATH_MAX], bad[PATH_MAX], *p;
		root = strdup(root);
		setenv("XDG_CONFIG_HOME", dir, 1), unsetenv("QALAM_DIR");
		snprintf(two, sizeof two, "%s/a b/two", dir), snprintf(bad, sizeof bad, "%s/one/0001.sheet", dir);
		snprintf(cmd, sizeof cmd, "change-directory %s/", two);
		CHECK(ui_command(cmd) && !strcmp(root, two) && !strcmp(base(book.dir), "notes") && book.n == 1);
		p = ui_dir("QALAM_DIR", "books", "~/notes"); CHECK(!strcmp(p, two)); free(p);
		accept_dir(bad); CHECK(!strcmp(root, two));
		accept_dir(dir); CHECK(!strcmp(root, dir) && use_book("one"));
		setenv("QALAM_DIR", "/elsewhere/", 1);
		p = ui_dir("QALAM_DIR", "books", "~/notes"); CHECK(!strcmp(p, "/elsewhere")); free(p);
		cmd_dir(0); ui_shot("/dev/null", 1920, 1280); ui_command("prompt-choose ");
	}
	{       /* the help: read, and left by any of these; nothing happens behind it */
		static const char *const out[] = { "<f1>", "ESC", "q", "C-g", "RET", "e" };
		for(size_t i = 0; i < sizeof out / sizeof *out; i++) {
			ui_press("<f1>"); CHECK(ui_helping());
			ui_press("SPC"), ui_press("<up>"); CHECK(ui_helping());
			ui_shot("/dev/null", 1000, 700);
			ui_press(out[i]); CHECK(!ui_helping());
		}
	}
	for(const Key *q = keys; q->seq; q++) {     /* every key has its command */
		const Cmd *c;
		for(c = all; c->name && strcmp(c->name, q->cmd); c++) {}
		CHECK(c->name || !strcmp(q->cmd, "execute-extended-command"));
	}
	book_close(&book);
	snprintf(cmd, sizeof cmd, "rm -r '%s'", dir);
	if(system(cmd)) {}
	printf(failed ? "%d checks failed\n" : "all checks passed\n", failed);
	return failed != 0;
}

static void
usage(FILE *f)
{
	fputs("usage: qalam [options] [book]\n"
	      "  book            a name among your books, or a directory; without it the last one used\n"
	      "  -n, --new       start on an empty sheet\n"
	      "  -d, --dir DIR   where the books are, this time; C-x d chooses for good\n"
	      "  -f, --fullscreen  begin on the whole screen; F11 changes it\n"
	      "  -e, --eval CMD  run a command as M-x does; may be repeated\n"
	      "  -b, --batch     no window: run the commands, save, leave\n"
	      "  --shot FILE     a picture of the window, implies --batch     --size WxH   --dpi N\n"
	      "  --selftest, -V, --version, -h, --help\n", f);
}

int
main(int argc, char **argv)
{
	static const struct option lo[] = {
		{ "new", 0, 0, 'n' }, { "dir", 1, 0, 'd' }, { "fullscreen", 0, 0, 'f' }, { "eval", 1, 0, 'e' }, { "batch", 0, 0, 'b' },
		{ "shot", 1, 0, 1 }, { "size", 1, 0, 2 }, { "dpi", 1, 0, 3 }, { "selftest", 0, 0, 4 },
		{ "version", 0, 0, 'V' }, { "help", 0, 0, 'h' }, { 0, 0, 0, 0 }
	};
	const char *dir = NULL, *shot = NULL, *ev[64];
	int c, fresh = 0, whole = 0, batch = 0, test = 0, w = 1920, h = 1280, nev = 0, bad = 0;
	double dpi = 220;
	char name[PATH_MAX] = "notes";
	size_t nc = 0;

	for(const Cmd *q = cmds; q->name; q++) all[nc++] = *q;
	all[nc++] = (Cmd){ "open-sheet", cmd_open_sheet, 0, "a sheet, counted from 0" };
	all[nc++] = (Cmd){ "none", cmd_none, 0, "do nothing" };
	while((c = getopt_long(argc, argv, "nd:fe:bVh", lo, NULL)) != -1)
		switch(c) {
		case 'n': fresh = 1; break;
		case 'd': dir = optarg; break;
		case 'f': whole = 1; break;
		case 'e': if(nev < 64) ev[nev++] = optarg; break;
		case 'b': batch = 1; break;
		case 1: shot = optarg, batch = 1; break;
		case 2: if(sscanf(optarg, "%dx%d", &w, &h) != 2 || w < 100 || h < 100 || w > 16384 || h > 16384) { usage(stderr); return 2; } break;
		case 3: dpi = atof(optarg); if(!(dpi >= 40 && dpi <= 1000)) { usage(stderr); return 2; } break;
		case 4: test = 1; break;
		case 'V': puts("qalam " VERSION); return 0;
		case 'h': usage(stdout); return 0;
		default: usage(stderr); return 2;
		}
	if(argc - optind > 1) { usage(stderr); return 2; }
	if(test) { ui_headless(&me, 220); return selftest(); }
	if(batch) ui_headless(&me, dpi);
	else if(!ui_open(&me, whole)) { fprintf(stderr, "qalam: cannot open the display\n"); return 1; }
	root = dir ? ui_path(dir) : ui_dir("QALAM_DIR", "books", "~/notes");
	if(optind < argc) snprintf(name, sizeof name, "%s", argv[optind]);
	else newest_book(name, sizeof name);
	if(!use_book(name)) { fprintf(stderr, "qalam: %s: %s\n", name, strerror(errno)); return 1; }
	if(batch) ui_shot("/dev/null", w, h);         /* gives the canvas its size */
	if(fresh && cur()->ink.n) cmd_new(0);
	if(volatile_dir && !batch) ui_msg(&c_warn, "%s is in memory and is lost at the next boot; C-x d chooses another place", book.dir);
	for(int i = 0; i < nev; i++) if(!ui_command(ev[i])) fprintf(stderr, "qalam: %s: no such command\n", ev[i]), bad = 1;
	if(batch) {
		if(shot) ui_shot(shot, w, h);
		finish();
		return bad;
	}
	ui_run();
	book_close(&book);
	return 0;
}
