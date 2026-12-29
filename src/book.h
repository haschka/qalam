/*
 * book.h - sheets of ink, and the books that hold them.
 *
 * A book is a directory; every sheet is a small text file in it, so a stroke
 * writes one sheet and never the whole book. Lengths are millimetres.
 *
 * MIT License.
 */
#ifndef BOOK_H
#define BOOK_H

#include <cairo.h>
#include <stddef.h>

typedef struct { float x, y, p; } Pt;                  /* p: pressure 0..1 */

enum { S_PEN, S_MARKER };
typedef struct {
	int ref;                    /* strokes never change; states share them  */
	int kind;
	unsigned rgb;
	float width;                /* mm at full pressure                      */
	int n;
	float x0, y0, x1, y1;       /* what it covers, its width included       */
	Pt p[];
} Stroke;

typedef struct { Stroke **v; int n, cap; } Ink;        /* in painting order */

enum { R_PLAIN, R_LINES, R_GRID, R_DOTS, R_N };
extern const char *const rule_names[R_N];

#define UNDO_MAX 200
typedef struct {
	int num;                    /* its file is NNNN.sheet                   */
	double w, h;                /* mm                                       */
	int rule, dark;
	Ink ink;
	Ink undo[UNDO_MAX], redo[UNDO_MAX];
	int nundo, nredo;
	int loaded, dirty;
	unsigned version;           /* counts changes, for the thumbnails       */
} Sheet;

typedef struct {
	char *dir;
	Sheet **v;
	int n, cap;
	int cur;
} Book;

Stroke *stroke_new(int kind, unsigned rgb, float width, const Pt *p, int n);
Stroke *stroke_moved(const Stroke *s, float dx, float dy);
void stroke_unref(Stroke *s);
float stroke_width(const Stroke *s, float pressure);

void ink_add(Ink *k, Stroke *s);                       /* takes the reference */
void ink_clear(Ink *k);

void sheet_keep(Sheet *s);                             /* before a change    */
int  sheet_undo(Sheet *s);
int  sheet_redo(Sheet *s);
/* rub out what lies within r of the way from a to b; 1 when something went,
 * and box is what to paint again */
int  sheet_rub(Sheet *s, Pt a, Pt b, float r, double box[4]);

int  book_open(Book *b, const char *dir);              /* 0 and errno        */
void book_close(Book *b);                              /* saves first        */
Sheet *book_sheet(Book *b, int i);                     /* loads it           */
Sheet *book_new_sheet(Book *b, int at, const Sheet *like);
int  book_delete_sheet(Book *b, int i);                /* into the trash     */
int  book_save(Book *b);                               /* sheets not written, 0 is good */
int  book_save_later(Book *b);  /* one sheet, in a thread: a card may take its time */
int  book_save_failed(void);    /* 1 once after a write in the thread failed        */
int  book_undelete(Book *b, int num, int at);
int  book_dirty(const Book *b);

void paper_draw(cairo_t *cr, const Sheet *s);          /* in mm              */
void stroke_draw(cairo_t *cr, const Stroke *s, int dark, int from); /* from: point */
void ink_draw(cairo_t *cr, const Sheet *s);
int  book_pdf(Book *b, const char *path, int only);    /* only: a sheet, -1 all */
int  sheet_png(Sheet *s, const char *path, double dpi);

#endif
