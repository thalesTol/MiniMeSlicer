// MiniMe Slicer: flat shapes for the Claude chat's modeling tools - text outlines, the colour areas of a picture or an SVG.
// Pure geometry (no GUI): every result is in scaled coordinates of millimetres (scale_(mm)), centred on (0, 0).
#ifndef slic3r_MiniMeShapes_hpp_
#define slic3r_MiniMeShapes_hpp_

#include "libslic3r/ExPolygon.hpp"

#include <string>
#include <vector>

namespace Slic3r { namespace MiniMe {

// one colour of a picture: its colour (0xRRGGBB), its area and its outline
struct ColourArea
{
    unsigned   rgb{0};
    double     area_mm2{0.};
    ExPolygons shape;
};

struct PictureOptions
{
    double                width_mm{0.};      // final width; 0 = from height_mm
    double                height_mm{0.};     // final height (front to back on the plate); 0 = from width_mm
    int                   max_colours{4};    // a photo / PNG is reduced to this many colours
    std::vector<unsigned> drop_colours;      // these colours (0xRRGGBB) become empty space, e.g. a white background
    double                drop_tolerance{60.}; // how near (RGB distance) a colour must be to a dropped one
    bool                  drop_background{false}; // the colour along the picture's border becomes empty space
    double                min_detail_mm{0.3}; // islands and holes smaller than this (across) are left out
    bool                  mirror{false};     // left-right, for a face printed face down
};

// The colour areas of a .png / .jpg / .bmp / .webp / .svg file, biggest first. They do not overlap and leave no gaps
// between colours. Throws std::runtime_error with a message for the user.
std::vector<ColourArea> picture_colour_areas(const std::string &path, const PictureOptions &options, std::string &note);

// The outline of a text (several lines with \n) in a font, scaled so the whole text is height_mm high.
// 'font' is a font name ("Arial Bold", "Impact") or a .ttf/.otf/.ttc file; empty = a bold default font.
// Returns the font file used in font_used. Throws std::runtime_error.
ExPolygons text_outline(const std::string &text, const std::string &font, double height_mm, std::string &font_used);

// the fonts on this computer whose name contains 'query' (all with an empty query), at most 'limit'
std::vector<std::string> font_names(const std::string &query, size_t limit);

}} // namespace Slic3r::MiniMe

#endif
