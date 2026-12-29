/*
 * book.c - strokes, sheets, books: painting them, rubbing them out, undo and
 * the files. No X11 in here.
 *
 *     qalam 1
 *     sheet 210 148 grid white
 *     pen 1a1a1a 0.60 3 1000 1000 500  1010 1002 520  ...
 *
 * A stroke is its kind, colour, width in mm and number of points, and then
 * the points: x and y in 1/100 mm and the pressure in 1/1000.
 *
 * MIT License.
 */
#define _GNU_SOURCE
#include "book.h"

#include <cairo-pdf.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

const char *const rule_names[R_N] = { "plain", "lines", "grid", "dots" };

static void *
xrealloc(void *p, size_t n)
{
	if(!(p = realloc(p, n ? n : 1))) { perror("qalam"); abort(); }
	return p;
}

/* ---------------------------------------------------------------- strokes */

/* a pen gives between a fifth and all of its width, a marker always all */
float
stroke_width(const Stroke *s, float p)
{
	if(s->kind == S_MARKER) return s->width;
	p = p < 0 ? 0 : p > 1 ? 1 : p;
	return s->width * (0.2f + 0.8f * powf(p, 0.8f));
}

Stroke *
stroke_new(int kind, unsigned rgb, float width, const Pt *p, int n)
{
	Stroke *s = xrealloc(NULL, sizeof *s + n * sizeof *p);
	s->ref = 1, s->kind = kind, s->rgb = rgb & 0xffffff, s->width = width, s->n = n;
	s->x0 = s->y0 = 1e9f, s->x1 = s->y1 = -1e9f;
	memcpy(s->p, p, n * sizeof *p);
	for(int i = 0; i < n; i++) {
		s->x0 = fminf(s->x0, p[i].x), s->x1 = fmaxf(s->x1, p[i].x);
		s->y0 = fminf(s->y0, p[i].y), s->y1 = fmaxf(s->y1, p[i].y);
	}
	s->x0 -= width / 2, s->y0 -= width / 2, s->x1 += width / 2, s->y1 += width / 2;
	return s;
}

Stroke *
stroke_moved(const Stroke *s, float dx, float dy)
{
	Stroke *t = stroke_new(s->kind, s->rgb, s->width, s->p, s->n);
	for(int i = 0; i < t->n; i++) t->p[i].x += dx, t->p[i].y += dy;
	t->x0 += dx, t->x1 += dx, t->y0 += dy, t->y1 += dy;
	return t;
}

void stroke_unref(Stroke *s) { if(!--s->ref) free(s); }

void
ink_add(Ink *k, Stroke *s)
{
	if(k->n == k->cap) k->v = xrealloc(k->v, (k->cap = k->cap * 2 + 64) * sizeof *k->v);
	k->v[k->n++] = s;
}

void
ink_clear(Ink *k)
{
	for(int i = 0; i < k->n; i++) stroke_unref(k->v[i]);
	free(k->v);
	memset(k, 0, sizeof *k);
}

/* a state is a list of pointers: a few kilobytes, however much ink there is */
static Ink
ink_copy(const Ink *k)
{
	Ink c = { xrealloc(NULL, k->n * sizeof *k->v), k->n, k->n };
	for(int i = 0; i < k->n; i++) (c.v[i] = k->v[i])->ref++;
	return c;
}

static void
push(Ink *stack, int *n, Ink k)
{
	if(*n == UNDO_MAX) {
		ink_clear(&stack[0]);
		memmove(stack, stack + 1, (UNDO_MAX - 1) * sizeof *stack);
		(*n)--;
	}
	stack[(*n)++] = k;
}

void
sheet_keep(Sheet *s)
{
	push(s->undo, &s->nundo, ink_copy(&s->ink));
	while(s->nredo) ink_clear(&s->redo[--s->nredo]);
	s->dirty = 1, s->version++;
}

int
sheet_undo(Sheet *s)
{
	if(!s->nundo) return 0;
	push(s->redo, &s->nredo, s->ink);
	s->ink = s->undo[--s->nundo];
	s->dirty = 1, s->version++;
	return 1;
}

int
sheet_redo(Sheet *s)
{
	if(!s->nredo) return 0;
	push(s->undo, &s->nundo, s->ink);
	s->ink = s->redo[--s->nredo];
	s->dirty = 1, s->version++;
	return 1;
}

/* ----------------------------------------------------------------- rubber */

static float
seg_dist(Pt q, Pt a, Pt b)
{
	float dx = b.x - a.x, dy = b.y - a.y, l = dx * dx + dy * dy;
	float t = l > 0 ? ((q.x - a.x) * dx + (q.y - a.y) * dy) / l : 0;
	t = t < 0 ? 0 : t > 1 ? 1 : t;
	return hypotf(q.x - a.x - t * dx, q.y - a.y - t * dy);
}

/* A stroke that is touched is cut: its points are first set as densely as the
 * cut has to be clean, then the runs that stay become strokes of their own. */
int
sheet_rub(Sheet *s, Pt a, Pt b, float r, double box[4])
{
	float x0 = fminf(a.x, b.x) - r, x1 = fmaxf(a.x, b.x) + r;
	float y0 = fminf(a.y, b.y) - r, y1 = fmaxf(a.y, b.y) + r;
	Ink out = { 0 };
	int any = 0;
	for(int i = 0; i < s->ink.n; i++) {
		Stroke *k = s->ink.v[i];
		Pt *d;
		int n = 0, cap, from = 0, cut = 0;
		if(k->x1 < x0 || k->x0 > x1 || k->y1 < y0 || k->y0 > y1) { ink_add(&out, k); continue; }
		cap = 1;
		for(int j = 1; j < k->n; j++) cap += 1 + (int)(hypotf(k->p[j].x - k->p[j-1].x, k->p[j].y - k->p[j-1].y) / 0.2f);
		d = xrealloc(NULL, cap * sizeof *d);
		d[n++] = k->p[0];
		for(int j = 1; j < k->n; j++) {
			Pt p = k->p[j-1], q = k->p[j];
			int m = 1 + (int)(hypotf(q.x - p.x, q.y - p.y) / 0.2f);
			for(int u = 1; u <= m && n < cap; u++) {
				float t = (float)u / m;
				d[n++] = (Pt){ p.x + (q.x - p.x) * t, p.y + (q.y - p.y) * t, p.p + (q.p - p.p) * t };
			}
		}
		for(int j = 0; j < n && !cut; j++) cut = seg_dist(d[j], a, b) < r + stroke_width(k, d[j].p) / 2;
		if(!cut) { ink_add(&out, k); free(d); continue; }
		for(int j = 0; j <= n; j++)
			if(j == n || seg_dist(d[j], a, b) < r + stroke_width(k, d[j].p) / 2) {
				if(j - from > 0) ink_add(&out, stroke_new(k->kind, k->rgb, k->width, d + from, j - from));
				from = j + 1;
			}
		free(d);
		if(!any) box[0] = k->x0, box[1] = k->y0, box[2] = k->x1, box[3] = k->y1;
		box[0] = fmin(box[0], k->x0), box[1] = fmin(box[1], k->y0);
		box[2] = fmax(box[2], k->x1), box[3] = fmax(box[3], k->y1);
		any = 1;
		stroke_unref(k);
	}
	free(s->ink.v);
	s->ink = out;
	if(any) s->dirty = 1, s->version++;
	return any;
}

/* --------------------------------------------------------------- painting */

static void
rgb(cairo_t *cr, unsigned c)
{
	cairo_set_source_rgb(cr, (c >> 16 & 255) / 255.0, (c >> 8 & 255) / 255.0, (c & 255) / 255.0);
}

void
paper_draw(cairo_t *cr, const Sheet *s)
{
	const double step = s->rule == R_LINES ? 8 : 5;
	cairo_save(cr);
	rgb(cr, s->dark ? 0x000000 : 0xffffff);
	cairo_rectangle(cr, 0, 0, s->w, s->h);
	cairo_fill(cr);
	rgb(cr, s->dark ? 0x24404e : 0xc9dfea);
	cairo_set_line_width(cr, 0.15);
	if(s->rule == R_LINES || s->rule == R_GRID)
		for(double y = s->rule == R_LINES ? 2 * step : step; y < s->h - 1; y += step) cairo_move_to(cr, 0, y), cairo_line_to(cr, s->w, y);
	if(s->rule == R_GRID)
		for(double x = step; x < s->w - 1; x += step) cairo_move_to(cr, x, 0), cairo_line_to(cr, x, s->h);
	cairo_stroke(cr);
	if(s->rule == R_DOTS) {
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		cairo_set_line_width(cr, 0.45);
		rgb(cr, s->dark ? 0x3a6377 : 0x9fbccb);
		for(double y = step; y < s->h - 1; y += step)
			for(double x = step; x < s->w - 1; x += step) cairo_move_to(cr, x, y), cairo_line_to(cr, x, y);
		cairo_stroke(cr);
	}
	cairo_restore(cr);
}

/* white ink on white paper is black, and the other way round */
static unsigned
seen(unsigned c, int dark)
{
	if(dark && c == 0x000000) return 0xffffff;
	if(!dark && c == 0xffffff) return 0x000000;
	return c;
}

static Pt
mid(Pt a, Pt b)
{
	return (Pt){ (a.x + b.x) / 2, (a.y + b.y) / 2, (a.p + b.p) / 2 };
}

/* Points are the corners of a curve that runs through the middles between
 * them. A pen changes its width along the way, so it is laid down in pieces;
 * the pieces from point `from` on are what a stroke being drawn adds. */
void
stroke_draw(cairo_t *cr, const Stroke *s, int dark, int from)
{
	cairo_save(cr);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
	rgb(cr, seen(s->rgb, dark));
	/* a marker colours the paper and leaves the ink readable; twice over the
	 * same place is no darker */
	if(s->kind == S_MARKER && dark)          /* under white ink it has to be dim */
		rgb(cr, (s->rgb >> 16 & 255) * 2 / 5 << 16 | (s->rgb >> 8 & 255) * 2 / 5 << 8 | (s->rgb & 255) * 2 / 5);
	if(s->kind == S_MARKER) cairo_set_operator(cr, dark ? CAIRO_OPERATOR_LIGHTEN : CAIRO_OPERATOR_DARKEN);
	if(s->n == 1) {
		cairo_set_line_width(cr, stroke_width(s, s->p[0].p));
		cairo_move_to(cr, s->p[0].x, s->p[0].y);
		cairo_line_to(cr, s->p[0].x, s->p[0].y);
		cairo_stroke(cr);
	} else if(s->kind == S_MARKER) {
		cairo_set_line_width(cr, s->width);
		from = from > 1 ? from - 1 : 0;
		cairo_move_to(cr, s->p[from].x, s->p[from].y);
		for(int i = from + 1; i < s->n; i++) cairo_line_to(cr, s->p[i].x, s->p[i].y);
		cairo_stroke(cr);
	} else
		for(int i = from > 1 ? from : 1; i < s->n; i++) {
			Pt c = s->p[i-1], b = i == s->n - 1 ? s->p[i] : mid(c, s->p[i]);
			Pt a = i == 1 ? c : mid(s->p[i-2], c);
			float len = hypotf(c.x - a.x, c.y - a.y) + hypotf(b.x - c.x, b.y - c.y);
			int m = 1 + (int)fminf(24, len / fmaxf(0.3f, s->width * 0.5f));
			float wa = stroke_width(s, a.p), wb = stroke_width(s, b.p);
			if(fabsf(wa - wb) < 0.03f * s->width) m = len > 1 ? (m < 6 ? 6 : m) : m;
			cairo_move_to(cr, a.x, a.y);
			for(int j = 1; j <= m; j++) {
				float t = (float)j / m, u = 1 - t;
				cairo_set_line_width(cr, wa + (wb - wa) * (t - 0.5f / m));
				cairo_line_to(cr, u * u * a.x + 2 * u * t * c.x + t * t * b.x, u * u * a.y + 2 * u * t * c.y + t * t * b.y);
				if(j < m && fabsf(wa - wb) >= 0.03f * s->width) {
					double x, y;
					cairo_get_current_point(cr, &x, &y);
					cairo_stroke(cr);
					cairo_move_to(cr, x, y);
				}
			}
			cairo_stroke(cr);
		}
	cairo_restore(cr);
}

/* markers lie under the ink, whenever they were drawn */
void
ink_draw(cairo_t *cr, const Sheet *s)
{
	double x0, y0, x1, y1;
	cairo_clip_extents(cr, &x0, &y0, &x1, &y1);
	for(int pass = 0; pass < 2; pass++)
		for(int i = 0; i < s->ink.n; i++) {
			const Stroke *k = s->ink.v[i];
			if((k->kind == S_MARKER) == pass) continue;
			if(k->x1 < x0 || k->x0 > x1 || k->y1 < y0 || k->y0 > y1) continue;
			stroke_draw(cr, k, s->dark, 0);
		}
}

/* ------------------------------------------------------------------ files */

static char *
sheet_path(const Book *b, int num, const char *ext)
{
	char *p;
	if(asprintf(&p, "%s/%04d.%s", b->dir, num, ext) < 0) abort();
	return p;
}

static int
sheet_read(Book *b, Sheet *s)
{
	char *path = sheet_path(b, s->num, "sheet"), rule[16], paper[16], kind[16];
	FILE *f = fopen(path, "r");
	int v, ok = 0;
	free(path);
	if(!f) return 0;
	if(fscanf(f, "qalam %d sheet %lf %lf %15s %15s", &v, &s->w, &s->h, rule, paper) == 5 && v == 1
	   && s->w >= 10 && s->h >= 10 && s->w <= 2000 && s->h <= 2000) {
		unsigned c;
		float w;
		int n;
		ok = 1;
		s->rule = 0;
		for(int i = 0; i < R_N; i++) if(!strcmp(rule, rule_names[i])) s->rule = i;
		s->dark = !strcmp(paper, "black");
		while(fscanf(f, "%15s %x %f %d", kind, &c, &w, &n) == 4) {
			Pt *p;
			int i;
			if(n < 1 || n > 10000000 || !(w > 0 && w < 100)) { ok = 0; break; }
			p = xrealloc(NULL, n * sizeof *p);
			for(i = 0; i < n; i++) {
				int x, y, q;
				if(fscanf(f, "%d %d %d", &x, &y, &q) != 3) break;
				p[i] = (Pt){ x / 100.0f, y / 100.0f, q / 1000.0f };
			}
			if(i == n) ink_add(&s->ink, stroke_new(!strcmp(kind, "marker") ? S_MARKER : S_PEN, c, w, p, n));
			free(p);
			if(i < n) { ok = 0; break; }
		}
		if(!feof(f)) ok = 0;
	}
	fclose(f);
	return ok;
}

static char *
sheet_text(const Sheet *s, size_t *len)
{
	char *buf = NULL;
	FILE *f = open_memstream(&buf, len);
	if(!f) return NULL;
	fprintf(f, "qalam 1\nsheet %g %g %s %s\n", s->w, s->h, rule_names[s->rule], s->dark ? "black" : "white");
	for(int i = 0; i < s->ink.n; i++) {
		const Stroke *k = s->ink.v[i];
		fprintf(f, "%s %06x %.3f %d", k->kind == S_MARKER ? "marker" : "pen", k->rgb, k->width, k->n);
		for(int j = 0; j < k->n; j++)
			fprintf(f, "%s%ld %ld %ld", j % 8 ? "  " : "\n ", lroundf(k->p[j].x * 100), lroundf(k->p[j].y * 100), lroundf(k->p[j].p * 1000));
		fputc('\n', f);
	}
	if(fclose(f)) { free(buf); return NULL; }
	return buf;
}

/* beside the file, and then in its place: a crash leaves the old or the new */
static int
write_file(const char *path, const char *tmp, const char *buf, size_t len)
{
	FILE *f = fopen(tmp, "w");
	int ok;
	if(!f) return 0;
	ok = fwrite(buf, 1, len, f) == len && !fflush(f) && !fsync(fileno(f));
	ok = !fclose(f) && ok && !rename(tmp, path);
	if(!ok) { int e = errno; unlink(tmp); errno = e; }
	return ok;
}

static struct { pthread_t t; int busy, failed; atomic_int done; Sheet *s; char *path, *tmp, *buf; size_t len; int ok; } job;

static void *
job_run(void *arg)
{
	job.ok = write_file(job.path, job.tmp, job.buf, job.len);
	atomic_store(&job.done, 1);
	return arg;
}

/* wait: until the thread is through; else only look */
static void
job_end(int wait)
{
	if(!job.busy || (!wait && !atomic_load(&job.done))) return;
	pthread_join(job.t, NULL);
	job.busy = 0;
	if(!job.ok) job.s->dirty = 1, job.failed = 1;
	free(job.path), free(job.tmp), free(job.buf);
}

static int
sheet_write(Book *b, Sheet *s)
{
	char *path, *tmp, *buf;
	size_t len = 0;
	int ok;
	job_end(1);
	path = sheet_path(b, s->num, "sheet"), tmp = sheet_path(b, s->num, "tmp"), buf = sheet_text(s, &len);
	ok = buf && write_file(path, tmp, buf, len);
	free(path), free(tmp), free(buf);
	if(ok) s->dirty = 0;
	return ok;
}

int
book_save_later(Book *b)
{
	Sheet *s = NULL;
	job_end(0);
	if(job.busy) return 0;
	for(int i = 0; i < b->n && !s; i++) if(b->v[i]->dirty) s = b->v[i];
	if(!s) return 0;
	atomic_store(&job.done, 0);
	job.s = s, job.path = sheet_path(b, s->num, "sheet"), job.tmp = sheet_path(b, s->num, "tmp");
	if(!(job.buf = sheet_text(s, &job.len)) || pthread_create(&job.t, NULL, job_run, NULL)) {
		free(job.path), free(job.tmp), free(job.buf);
		return !sheet_write(b, s) ? job.failed = 1 : 0;
	}
	job.busy = 1, s->dirty = 0;
	return 1;
}

int
book_save_failed(void)
{
	int f;
	job_end(0);
	f = job.failed;
	job.failed = 0;
	return f;
}

static int
num_cmp(const void *a, const void *b)
{
	return (*(Sheet *const *)a)->num - (*(Sheet *const *)b)->num;
}

/* The order of the sheets is that of their numbers, unless a file "order"
 * says otherwise: one number a line. */
static void
read_order(Book *b)
{
	char *p;
	FILE *f;
	int num, at = 0;
	if(asprintf(&p, "%s/order", b->dir) < 0) abort();
	if((f = fopen(p, "r"))) {
		while(at < b->n && fscanf(f, "%d", &num) == 1)
			for(int i = at; i < b->n; i++)
				if(b->v[i]->num == num) {
					Sheet *s = b->v[i];
					memmove(&b->v[at+1], &b->v[at], (i - at) * sizeof *b->v);
					b->v[at++] = s;
					break;
				}
		fclose(f);
	}
	free(p);
}

static void
write_order(Book *b)
{
	char *p, *t;
	FILE *f;
	if(asprintf(&p, "%s/order", b->dir) < 0 || asprintf(&t, "%s/order.tmp", b->dir) < 0) abort();
	if((f = fopen(t, "w"))) {
		for(int i = 0; i < b->n; i++) fprintf(f, "%d\n", b->v[i]->num);
		if(!fclose(f)) { if(rename(t, p)) unlink(t); }
	}
	free(p);
	free(t);
}

static void
insert(Book *b, int at, Sheet *s)
{
	if(b->n == b->cap) b->v = xrealloc(b->v, (b->cap = b->cap * 2 + 16) * sizeof *b->v);
	memmove(&b->v[at+1], &b->v[at], (b->n - at) * sizeof *b->v);
	b->v[at] = s, b->n++;
}

static int
mkdirs(const char *path)
{
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s", path);
	for(char *q = p + 1; *q; q++)
		if(*q == '/') { *q = 0; if(mkdir(p, 0777) && errno != EEXIST) return 0; *q = '/'; }
	return !mkdir(p, 0777) || errno == EEXIST;
}

int
book_open(Book *b, const char *dir)
{
	DIR *d;
	struct dirent *e;
	memset(b, 0, sizeof *b);
	if(!mkdirs(dir) || !(d = opendir(dir))) return 0;
	if(!(b->dir = strdup(dir))) abort();
	while((e = readdir(d))) {
		int num, end = 0;
		Sheet *s;
		if(sscanf(e->d_name, "%d.sheet%n", &num, &end) != 1 || !end || e->d_name[end] || num < 1) continue;
		s = xrealloc(NULL, sizeof *s);
		memset(s, 0, sizeof *s);
		s->num = num;
		insert(b, b->n, s);
	}
	closedir(d);
	if(b->n) qsort(b->v, b->n, sizeof *b->v, num_cmp), read_order(b);
	b->cur = b->n ? b->n - 1 : 0;
	return 1;
}

static void
sheet_free(Sheet *s)
{
	ink_clear(&s->ink);
	while(s->nundo) ink_clear(&s->undo[--s->nundo]);
	while(s->nredo) ink_clear(&s->redo[--s->nredo]);
	free(s);
}

void
book_close(Book *b)
{
	if(!b->dir) return;
	book_save(b);
	for(int i = 0; i < b->n; i++) sheet_free(b->v[i]);
	free(b->v);
	free(b->dir);
	memset(b, 0, sizeof *b);
}

/* a sheet that cannot be read is never written over: it is moved to a new
 * number, and its file stays */
Sheet *
book_sheet(Book *b, int i)
{
	Sheet *s;
	if(i < 0 || i >= b->n) return NULL;
	s = b->v[i];
	if(!s->loaded) {
		s->loaded = 1;
		s->w = 210, s->h = 148;
		if(!sheet_read(b, s)) {
			char *from = sheet_path(b, s->num, "sheet"), *to = sheet_path(b, s->num, "damaged");
			if(!rename(from, to)) fprintf(stderr, "qalam: %s is damaged and was kept as %s; what could be read is shown\n", from, to);
			free(from);
			free(to);
			s->dirty = 1;
		}
	}
	return s;
}

Sheet *
book_new_sheet(Book *b, int at, const Sheet *like)
{
	Sheet *s = xrealloc(NULL, sizeof *s);
	int last = at == b->n;
	memset(s, 0, sizeof *s);
	s->w = 210, s->h = 148, s->loaded = 1, s->dirty = 1;
	if(like) s->w = like->w, s->h = like->h, s->rule = like->rule, s->dark = like->dark;
	for(int i = 0; i < b->n; i++) if(b->v[i]->num > s->num) s->num = b->v[i]->num;
	s->num++;
	for(;; s->num++) {      /* nor the number of one in the trash */
		char *p = sheet_path(b, s->num, "deleted"), *q = sheet_path(b, s->num, "damaged");
		int there = !access(p, F_OK) || !access(q, F_OK);
		free(p);
		free(q);
		if(!there) break;
	}
	insert(b, at, s);
	b->cur = at;
	if(!last) write_order(b);
	return s;
}

int
book_delete_sheet(Book *b, int i)
{
	Sheet *s = book_sheet(b, i);
	char *from, *to;
	int ok;
	if(!s) return 0;
	job_end(1);
	if(s->dirty && !sheet_write(b, s)) return 0;
	from = sheet_path(b, s->num, "sheet"), to = sheet_path(b, s->num, "deleted");
	ok = !rename(from, to);
	free(from);
	free(to);
	if(!ok) return 0;
	sheet_free(s);
	memmove(&b->v[i], &b->v[i+1], (b->n - i - 1) * sizeof *b->v);
	b->n--;
	if(b->cur >= b->n) b->cur = b->n ? b->n - 1 : 0;
	write_order(b);
	return 1;
}

int
book_undelete(Book *b, int num, int at)
{
	char *from = sheet_path(b, num, "deleted"), *to = sheet_path(b, num, "sheet");
	int ok = access(to, F_OK) && !rename(from, to);
	free(from);
	free(to);
	if(ok) {
		Sheet *s = xrealloc(NULL, sizeof *s);
		memset(s, 0, sizeof *s);
		s->num = num;
		if(at > b->n) at = b->n;
		insert(b, at, s);
		b->cur = at;
		write_order(b);
	}
	return ok;
}

int
book_dirty(const Book *b)
{
	if(job.busy) return 1;
	for(int i = 0; i < b->n; i++) if(b->v[i]->dirty) return 1;
	return 0;
}

int
book_save(Book *b)
{
	int bad = 0;
	job_end(1);
	for(int i = 0; i < b->n; i++) if(b->v[i]->dirty && !sheet_write(b, b->v[i])) bad++;
	return bad;
}

/* ----------------------------------------------------------------- export */

int
book_pdf(Book *b, const char *path, int only)
{
	const double pt = 72 / 25.4;
	cairo_surface_t *f = cairo_pdf_surface_create(path, 210 * pt, 148 * pt);
	cairo_t *cr = cairo_create(f);
	int ok;
	for(int i = 0; i < b->n; i++) {
		Sheet *s;
		if(only >= 0 && i != only) continue;
		s = book_sheet(b, i);
		cairo_pdf_surface_set_size(f, s->w * pt, s->h * pt);
		cairo_save(cr);
		cairo_scale(cr, pt, pt);
		paper_draw(cr, s);
		ink_draw(cr, s);
		cairo_restore(cr);
		cairo_show_page(cr);
	}
	cairo_destroy(cr);
	cairo_surface_finish(f);
	ok = cairo_surface_status(f) == CAIRO_STATUS_SUCCESS;
	cairo_surface_destroy(f);
	return ok;
}

int
sheet_png(Sheet *s, const char *path, double dpi)
{
	double k = dpi / 25.4;
	cairo_surface_t *f = cairo_image_surface_create(CAIRO_FORMAT_RGB24, (int)ceil(s->w * k), (int)ceil(s->h * k));
	cairo_t *cr = cairo_create(f);
	int ok;
	cairo_scale(cr, k, k);
	paper_draw(cr, s);
	ink_draw(cr, s);
	cairo_destroy(cr);
	ok = !cairo_surface_write_to_png(f, path);
	cairo_surface_destroy(f);
	return ok;
}
