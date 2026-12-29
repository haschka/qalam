# qalam

**A notebook for a pen, on X11.** Ink as wide as the pen is pressed, the other end of the pen rubs it
out, and a finger turns the sheet. A *qalam* is the reed pen of Arabic calligraphy.

Plain C, Xlib, XInput 2, cairo and pango. It shares its interface with nebu, veda, pinsel, xfiles and moiety: white
DejaVu Sans Mono 8 on black, `#66ccff` for focus, emacs keys, `M-x`, and every length from the font and
`Xft.dpi`. Buttons are 9 mm wide, for fingers.

![qalam](docs/screenshot.png)

* **The pen.** Pressure makes the line wider. The eraser end rubs out whatever tool is chosen, and cuts through a
  stroke where it touches it. The side button moves the sheet.
* **The hand.** While the pen is near, what touches the glass is a hand and does nothing. Otherwise a swipe turns
  the sheet, and two fingers zoom and move it.
* **Sheets and books.** Turning past the last sheet begins a new one. `TAB` shows all sheets, a tap opens one.
* **Tools.** Pen, marker (it colours the paper under the ink), rubber, line, rectangle, ellipse, and a lasso to
  move, copy and delete. 200 steps of undo for every sheet. Plain, lined, squared or dotted paper, white or black.
* **Nothing to save.** A sheet is written when the pen rests, in a thread of its own, beside the old file and then in its
  place. `C-x C-w` writes the book as a PDF of vectors.

## Run

    qalam              # the book used last, at its last sheet
    qalam -n           # ... on an empty sheet
    qalam -f           # on the whole screen; F11 or the corners at the top right change it
    qalam physics      # a book by its name, made when there is none

Books are directories in `~/notes`. `C-x d`, or the folder button, chooses another place and remembers it in
`~/.config/qalam/directory`. For one time, `-d` or `QALAM_DIR` say where. The X resource `qalam.books` holds until
something is chosen:

    qalam.books: /data/notes

When that place is in memory (tmpfs) and would be lost at the next boot, qalam says so.

## Files

A sheet is a text file, `0001.sheet`; lengths are millimetres:

    qalam 1
    sheet 210 148 grid white
    pen 1a5fb4 0.600 3
     1000 1000 500  1010 1002 520  1020 1004 540

A stroke has a kind, a colour, a width and a number of points, each with x and y in 1/100 mm and pressure in 1/1000. A
deleted sheet stays in the book as `0001.deleted`; rename it to get it back. `order` has the numbers of the
sheets in their order when that is not the order of their numbers.

## Build

Needs a C compiler, `pkg-config` and the development files of `x11`, `xi`, `cairo` and `pangocairo`.

    ./autogen.sh      # only in a git checkout
    ./configure
    make
    make check
    make install      # the default prefix is /usr/local

`gentoo/` holds a live ebuild.
