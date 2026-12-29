# Copyright 2026 Thomas Haschka
# Distributed under the terms of the MIT License

EAPI=8

# Live ebuild: builds the default branch of the GitHub repository.  The
# checkout carries no generated configure, so autotools regenerates it.
EGIT_REPO_URI="https://github.com/haschka/qalam.git"

# configure.ac has no LT_INIT, so eautoreconf never runs libtoolize.
WANT_LIBTOOL=none

inherit autotools git-r3 optfeature

DESCRIPTION="Notebook for a pen with pressure and eraser, on X11"
HOMEPAGE="https://github.com/haschka/qalam"

LICENSE="MIT"
SLOT="0"
# live ebuild, deliberately without KEYWORDS

RDEPEND="
	x11-libs/cairo[X]
	>=x11-libs/pango-1.44[X]
	x11-libs/libX11
	x11-libs/libXi
"
DEPEND="${RDEPEND}"
BDEPEND="virtual/pkgconfig"

src_prepare() {
	default
	eautoreconf
}

src_install() {
	default
	dodoc LICENSE
}

pkg_postinst() {
	elog "Books are kept in ~/notes.  C-x d in qalam, or the folder button, chooses"
	elog "another place and remembers it; qalam -d DIR does so for one time."

	optfeature "the interface font, DejaVu Sans Mono, shared with nebu, pinsel and veda" \
		media-fonts/dejavu
}
