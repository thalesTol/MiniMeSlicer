// MiniMe Slicer: flat shapes for the Claude chat's modeling tools (see MiniMeShapes.hpp)
#include "MiniMeShapes.hpp"

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Emboss.hpp"
#include "libslic3r/EmbossShape.hpp"
#include "libslic3r/NSVGUtils.hpp"
#include "libslic3r/TextConfiguration.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/convert.hpp>
#include <boost/nowide/fstream.hpp>

#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <map>
#include <stdexcept>

namespace Slic3r { namespace MiniMe {

namespace {

namespace fs = boost::filesystem;

std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return s;
}

// "Arial Bold" and "arial-bold" and "ArialBold" alike
std::string squash(const std::string &s)
{
    std::string out;
    for (unsigned char c : s)
        if (std::isalnum(c))
            out += char(std::tolower(c));
    return out;
}

double rgb_distance(unsigned a, unsigned b)
{
    const double dr = double(int((a >> 16) & 0xFF) - int((b >> 16) & 0xFF));
    const double dg = double(int((a >> 8) & 0xFF) - int((b >> 8) & 0xFF));
    const double db = double(int(a & 0xFF) - int(b & 0xFF));
    return std::sqrt(dr * dr + dg * dg + db * db);
}

// scales the shapes so they are width x height mm (one of them may be 0: keeps the proportions), centred on (0, 0)
void fit_size(std::vector<ColourArea> &areas, const PictureOptions &o)
{
    BoundingBox bb;
    for (const ColourArea &a : areas)
        for (const ExPolygon &ex : a.shape)
            bb.merge(get_extents(ex));
    if (!bb.defined || bb.size().x() <= 0 || bb.size().y() <= 0)
        throw std::runtime_error("the picture has nothing left to make (everything was dropped?)");
    const double w = unscale<double>(bb.size().x()), h = unscale<double>(bb.size().y());
    double f = 1.;
    if (o.width_mm > 0.)
        f = o.width_mm / w;
    else if (o.height_mm > 0.)
        f = o.height_mm / h;
    const Point c = bb.center();
    for (ColourArea &a : areas) {
        for (ExPolygon &ex : a.shape) {
            ex.translate(-c.x(), -c.y());
            if (std::abs(f - 1.) > 1e-9)
                ex.scale(f);
        }
        a.area_mm2 = 0.;
        for (const ExPolygon &ex : a.shape)
            a.area_mm2 += ex.area() * SCALING_FACTOR * SCALING_FACTOR;
    }
}

// leaves out islands and holes smaller than d mm across; keeps the areas apart and closes hairline gaps between them
void tidy(std::vector<ColourArea> &areas, double min_detail_mm, double gap_mm)
{
    const float  grow = float(scale_(gap_mm));
    const double min_area = scale_(min_detail_mm) * scale_(min_detail_mm);
    // smaller areas keep their exact shape; a bigger one gives way where they meet
    std::sort(areas.begin(), areas.end(), [](const ColourArea &a, const ColourArea &b) { return a.area_mm2 < b.area_mm2; });
    ExPolygons taken;
    for (ColourArea &a : areas) {
        ExPolygons s = grow > 0.f ? offset_ex(a.shape, grow) : a.shape;
        if (!taken.empty())
            s = diff_ex(s, taken);
        // an opening (shrink, then grow back) drops whatever is thinner than the detail size
        if (min_detail_mm > 0.)
            s = opening_ex(s, float(scale_(min_detail_mm / 2.)));
        ExPolygons kept;
        for (ExPolygon &ex : s) {
            if (std::abs(ex.contour.area()) < min_area)
                continue;
            ex.holes.erase(std::remove_if(ex.holes.begin(), ex.holes.end(), [min_area](const Polygon &h) { return std::abs(h.area()) < min_area; }),
                           ex.holes.end());
            kept.push_back(std::move(ex));
        }
        a.shape = std::move(kept);
        append(taken, a.shape);
        taken = union_ex(taken);
    }
    areas.erase(std::remove_if(areas.begin(), areas.end(), [](const ColourArea &a) { return a.shape.empty(); }), areas.end());
    for (ColourArea &a : areas) {
        a.area_mm2 = 0.;
        for (const ExPolygon &ex : a.shape)
            a.area_mm2 += ex.area() * SCALING_FACTOR * SCALING_FACTOR;
    }
    std::sort(areas.begin(), areas.end(), [](const ColourArea &a, const ColourArea &b) { return a.area_mm2 > b.area_mm2; });
}

bool dropped(unsigned rgb, const PictureOptions &o)
{
    for (unsigned d : o.drop_colours)
        if (rgb_distance(rgb, d) <= o.drop_tolerance)
            return true;
    return false;
}

// ---------------------------------------------------------------- SVG
std::vector<ColourArea> svg_areas(const std::string &path, const PictureOptions &o, std::string &note)
{
    NSVGimage_ptr image = nsvgParseFromFile(path, "mm", 96.f);
    if (!image || image->shapes == nullptr)
        throw std::runtime_error("MiniMe could not read the SVG (or it has no shapes)");
    // curves into lines within 0.02 mm of the SVG's own size (the tolerance is a squared, scaled distance, as the SVG tool's)
    NSVGLineParams param((0.02 * 0.02) / SCALING_FACTOR / SCALING_FACTOR);
    // the shapes in drawing order: a later one covers the earlier ones
    std::vector<unsigned> colours;
    for (NSVGshape *s = image->shapes; s != nullptr; s = s->next) {
        auto colour_of = [](const NSVGpaint &paint) -> unsigned {
            unsigned c = paint.color;
            if ((paint.type == NSVG_PAINT_LINEAR_GRADIENT || paint.type == NSVG_PAINT_RADIAL_GRADIENT) && paint.gradient != nullptr &&
                paint.gradient->nstops > 0)
                c = paint.gradient->stops[0].color;
            // nanosvg keeps 0xAABBGGRR
            return ((c & 0xFF) << 16) | (c & 0xFF00) | ((c >> 16) & 0xFF);
        };
        colours.push_back(colour_of(s->fill));
        colours.push_back(colour_of(s->stroke));
    }
    const ExPolygonsWithIds shapes = create_shape_with_ids(*image, param);
    std::map<unsigned, ExPolygons> by_colour;
    std::vector<unsigned>          order;
    for (const ExPolygonsWithId &s : shapes) {
        if (s.id >= colours.size() || s.expoly.empty())
            continue;
        const unsigned c = colours[s.id];
        // what this shape covers belongs to its colour from now on
        for (auto &[other, area] : by_colour)
            if (other != c)
                area = diff_ex(area, s.expoly);
        ExPolygons &mine = by_colour[c];
        append(mine, s.expoly);
        mine = union_ex(mine);
        if (std::find(order.begin(), order.end(), c) == order.end())
            order.push_back(c);
    }
    std::vector<ColourArea> out;
    for (unsigned c : order) {
        if (dropped(c, o) || by_colour[c].empty())
            continue;
        ColourArea a;
        a.rgb   = c;
        a.shape = by_colour[c];
        if (o.mirror)
            for (ExPolygon &ex : a.shape) {
                ex.scale(-1., 1.);
                ex.contour.make_counter_clockwise();
                for (Polygon &h : ex.holes)
                    h.make_clockwise();
            }
        out.push_back(std::move(a));
    }
    if (out.empty())
        throw std::runtime_error("the SVG has no filled shapes left");
    fit_size(out, o);
    tidy(out, o.min_detail_mm, 0.);
    note = "SVG: " + std::to_string(out.size()) + " colour(s) from its filled shapes";
    return out;
}

// ---------------------------------------------------------------- pictures
cv::Mat read_picture(const std::string &path)
{
    // through a buffer: cv::imread cannot open non-ASCII paths on Windows
    boost::nowide::ifstream f(path, std::ios::binary);
    if (!f)
        throw std::runtime_error("cannot open " + path);
    std::vector<unsigned char> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    cv::Mat img = cv::imdecode(data, cv::IMREAD_UNCHANGED);
    if (img.empty())
        throw std::runtime_error("MiniMe could not read the picture (png, jpg, bmp or webp)");
    // 8-bit BGRA
    if (img.depth() != CV_8U) {
        cv::Mat tmp;
        img.convertTo(tmp, CV_8U, img.depth() == CV_16U ? 1. / 257. : 1.);
        img = tmp;
    }
    cv::Mat bgra;
    if (img.channels() == 1)
        cv::cvtColor(img, bgra, cv::COLOR_GRAY2BGRA);
    else if (img.channels() == 3)
        cv::cvtColor(img, bgra, cv::COLOR_BGR2BGRA);
    else
        bgra = img;
    return bgra;
}

std::vector<ColourArea> raster_areas(const std::string &path, const PictureOptions &o, std::string &note)
{
    cv::Mat img = read_picture(path);
    // about 1200 pixels on the long side: enough detail, smooth edges when enlarged, quick
    const double long_side = std::max(img.cols, img.rows);
    const double f         = 1200. / long_side;
    if (std::abs(f - 1.) > 0.05)
        cv::resize(img, img, cv::Size(), f, f, f > 1. ? cv::INTER_CUBIC : cv::INTER_AREA);
    const int W = img.cols, H = img.rows;

    // the pixels that are material: not transparent, not a dropped colour
    cv::Mat solid(H, W, CV_8U, cv::Scalar(0));
    auto rgb_at = [&img](int x, int y) {
        const cv::Vec4b &p = img.at<cv::Vec4b>(y, x);
        return (unsigned(p[2]) << 16) | (unsigned(p[1]) << 8) | unsigned(p[0]);
    };
    PictureOptions opt = o;
    if (o.drop_background) {
        // the most common colour along the border (in steps of 32 per channel)
        std::map<unsigned, int> border;
        auto vote = [&](int x, int y) {
            if (img.at<cv::Vec4b>(y, x)[3] >= 128)
                ++border[rgb_at(x, y) & 0xE0E0E0];
        };
        for (int x = 0; x < W; ++x) { vote(x, 0); vote(x, H - 1); }
        for (int y = 0; y < H; ++y) { vote(0, y); vote(W - 1, y); }
        if (!border.empty()) {
            const auto best = std::max_element(border.begin(), border.end(), [](auto &a, auto &b) { return a.second < b.second; });
            // the average real colour of that bucket
            double r = 0, g = 0, b = 0;
            int    n = 0;
            auto add = [&](int x, int y) {
                if (img.at<cv::Vec4b>(y, x)[3] >= 128 && (rgb_at(x, y) & 0xE0E0E0) == best->first) {
                    const unsigned c = rgb_at(x, y);
                    r += (c >> 16) & 0xFF; g += (c >> 8) & 0xFF; b += c & 0xFF; ++n;
                }
            };
            for (int x = 0; x < W; ++x) { add(x, 0); add(x, H - 1); }
            for (int y = 0; y < H; ++y) { add(0, y); add(W - 1, y); }
            if (n > 0)
                opt.drop_colours.push_back((unsigned(r / n) << 16) | (unsigned(g / n) << 8) | unsigned(b / n));
        }
    }
    std::vector<cv::Vec3f> samples;
    std::vector<cv::Point> where;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const cv::Vec4b &p = img.at<cv::Vec4b>(y, x);
            if (p[3] < 128 || dropped(rgb_at(x, y), opt))
                continue;
            solid.at<unsigned char>(y, x) = 255;
            samples.emplace_back(float(p[0]), float(p[1]), float(p[2]));
            where.emplace_back(x, y);
        }
    if (samples.size() < 16)
        throw std::runtime_error("nothing is left of the picture (all transparent or dropped)");

    // reduce to the colours asked for (k-means, best of 3 starts)
    const int k = std::clamp(o.max_colours, 1, 16);
    cv::Mat   data(int(samples.size()), 3, CV_32F, samples.data());
    cv::Mat   labels, centers;
    const int kk = std::min<int>(k, int(samples.size()));
    cv::kmeans(data, kk, labels, cv::TermCriteria(cv::TermCriteria::EPS + cv::TermCriteria::COUNT, 30, 0.5), 3, cv::KMEANS_PP_CENTERS, centers);

    // a label image, cleaned of single stray pixels (median keeps edges)
    cv::Mat label_img(H, W, CV_8U, cv::Scalar(255));
    for (size_t i = 0; i < where.size(); ++i)
        label_img.at<unsigned char>(where[i]) = (unsigned char) labels.at<int>(int(i));
    cv::Mat smooth;
    cv::medianBlur(label_img, smooth, 5);

    const double mm_per_px = 1.; // sized later by fit_size
    std::vector<ColourArea> out;
    for (int l = 0; l < kk; ++l) {
        cv::Mat mask = (smooth == l);
        std::vector<std::vector<cv::Point>> contours;
        std::vector<cv::Vec4i>              hierarchy;
        cv::findContours(mask, contours, hierarchy, cv::RETR_CCOMP, cv::CHAIN_APPROX_NONE);
        if (contours.empty())
            continue;
        auto to_polygon = [&](const std::vector<cv::Point> &c) {
            std::vector<cv::Point> simple;
            cv::approxPolyDP(c, simple, 0.7, true);
            Polygon poly;
            for (const cv::Point &p : simple) {
                // pixel centres; y up on the plate; mirrored when asked
                const double x = (o.mirror ? (W - 1 - p.x) : p.x) * mm_per_px;
                const double y = (H - 1 - p.y) * mm_per_px;
                poly.points.emplace_back(scaled(x), scaled(y));
            }
            return poly;
        };
        ExPolygons shape;
        for (size_t i = 0; i < contours.size(); ++i) {
            if (hierarchy[i][3] >= 0 || contours[i].size() < 3)
                continue; // holes are taken with their outer contour
            ExPolygon ex(to_polygon(contours[i]));
            for (int h = hierarchy[i][2]; h >= 0; h = hierarchy[h][0])
                if (contours[h].size() >= 3)
                    ex.holes.push_back(to_polygon(contours[h]));
            ex.contour.make_counter_clockwise();
            for (Polygon &h : ex.holes)
                h.make_clockwise();
            shape.push_back(std::move(ex));
        }
        shape = union_ex(shape);
        if (shape.empty())
            continue;
        const cv::Vec3f &c = centers.at<cv::Vec3f>(l);
        ColourArea a;
        a.rgb   = (unsigned(std::clamp(c[2], 0.f, 255.f)) << 16) | (unsigned(std::clamp(c[1], 0.f, 255.f)) << 8) | unsigned(std::clamp(c[0], 0.f, 255.f));
        a.shape = std::move(shape);
        out.push_back(std::move(a));
    }
    if (out.empty())
        throw std::runtime_error("no colour area came out of the picture");
    fit_size(out, o);
    // traced edges sit half a pixel inside each area: close that seam, then tidy
    double px_mm = 0.;
    {
        BoundingBox bb;
        for (const ColourArea &a : out)
            for (const ExPolygon &ex : a.shape)
                bb.merge(get_extents(ex));
        px_mm = unscale<double>(std::max(bb.size().x(), bb.size().y())) / std::max(W, H);
    }
    tidy(out, o.min_detail_mm, px_mm * 0.8);
    note = "picture " + std::to_string(int(img.cols)) + " x " + std::to_string(int(img.rows)) + " px reduced to " + std::to_string(out.size()) +
           " colour(s); 1 px = " + std::to_string(std::round(px_mm * 1000.) / 1000.) + " mm";
    if (opt.drop_colours.size() > o.drop_colours.size()) {
        char hex[16];
        std::snprintf(hex, sizeof(hex), "#%06X", opt.drop_colours.back());
        note += "; background " + std::string(hex) + " left out";
    }
    return out;
}

// ---------------------------------------------------------------- fonts
struct FontEntry { std::string name, path; };

std::vector<FontEntry> all_fonts()
{
    std::vector<FontEntry> out;
    auto scan = [&out](const fs::path &dir) {
        boost::system::error_code ec;
        if (!fs::is_directory(dir, ec))
            return;
        for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string ext = lower(it->path().extension().string());
            if (ext == ".ttf" || ext == ".otf" || ext == ".ttc")
                out.push_back({it->path().stem().string(), it->path().string()});
        }
    };
#ifdef _WIN32
    for (const EmbossStyle &s : Emboss::get_font_list()) {
        std::string p = s.path;
        p.erase(std::find(p.begin(), p.end(), '\0'), p.end());
        if (!p.empty())
            out.push_back({s.name, p});
    }
    if (const char *la = std::getenv("LOCALAPPDATA"))
        scan(fs::path(boost::nowide::widen(la)) / "Microsoft" / "Windows" / "Fonts");
#elif __APPLE__
    scan("/System/Library/Fonts");
    scan("/Library/Fonts");
    if (const char *home = std::getenv("HOME"))
        scan(fs::path(home) / "Library" / "Fonts");
#else
    scan("/usr/share/fonts");
    scan("/usr/local/share/fonts");
    if (const char *home = std::getenv("HOME"))
        scan(fs::path(home) / ".fonts");
#endif
    return out;
}

std::string find_font(const std::string &font)
{
    boost::system::error_code ec;
    if (!font.empty() && fs::is_regular_file(fs::path(boost::nowide::widen(font)), ec))
        return font;
    const std::vector<FontEntry> fonts = all_fonts();
    std::vector<std::string>     wanted;
    if (!font.empty())
        wanted.push_back(font);
    else
        wanted = {"Arial Black", "Arial Bold", "Segoe UI Bold", "Helvetica Bold", "DejaVu Sans Bold", "Arial", "Helvetica", "DejaVu Sans"};
    for (const std::string &w : wanted) {
        const std::string q = squash(w);
        // the exact name first, then a name that starts with it, then one that contains it
        for (int pass = 0; pass < 3; ++pass)
            for (const FontEntry &f : fonts) {
                const std::string n = squash(f.name);
                if ((pass == 0 && n == q) || (pass == 1 && n.rfind(q, 0) == 0) || (pass == 2 && n.find(q) != std::string::npos))
                    return f.path;
            }
    }
    if (!font.empty())
        throw std::runtime_error("no font called '" + font + "' on this computer (list_fonts finds the names)");
    throw std::runtime_error("no usable font found on this computer; give 'font' as a .ttf file");
}

} // namespace

std::vector<ColourArea> picture_colour_areas(const std::string &path, const PictureOptions &options, std::string &note)
{
    if (options.width_mm <= 0. && options.height_mm <= 0.)
        throw std::runtime_error("give the size: width_mm or height_mm");
    const std::string ext = lower(fs::path(boost::nowide::widen(path)).extension().string());
    boost::system::error_code ec;
    if (!fs::is_regular_file(fs::path(boost::nowide::widen(path)), ec))
        throw std::runtime_error("no such file: " + path);
    if (ext == ".svg")
        return svg_areas(path, options, note);
    if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".bmp" || ext == ".webp" || ext == ".tif" || ext == ".tiff")
        return raster_areas(path, options, note);
    throw std::runtime_error("the picture must be .png, .jpg, .bmp, .webp, .tif or .svg");
}

ExPolygons text_outline(const std::string &text, const std::string &font, double height_mm, std::string &font_used)
{
    if (text.empty())
        throw std::runtime_error("give the 'text'");
    if (height_mm <= 0.)
        throw std::runtime_error("the text height must be above 0");
    font_used = find_font(font);
    std::unique_ptr<Emboss::FontFile> ff = Emboss::create_font_file(font_used.c_str());
    if (!ff)
        throw std::runtime_error("MiniMe could not open the font " + font_used);
    Emboss::FontFileWithCache fwc(std::move(ff));
    FontProp          fp;
    const double      standard_scale = Emboss::get_text_shape_scale(fp, *fwc.font_file);
    EmbossShape       es;
    ExPolygons        shape = Emboss::text2shapes(es, fwc, text.c_str(), fp, standard_scale).expolygons;
    if (shape.empty())
        throw std::runtime_error("the font has none of these letters");
    BoundingBox bb;
    for (const ExPolygon &ex : shape)
        bb.merge(get_extents(ex));
    if (!bb.defined || bb.size().y() <= 0)
        throw std::runtime_error("the text came out empty");
    const double f = scale_(height_mm) / double(bb.size().y());
    const Point  c = bb.center();
    for (ExPolygon &ex : shape) {
        ex.translate(-c.x(), -c.y());
        ex.scale(f);
    }
    return union_ex(shape);
}

std::vector<std::string> font_names(const std::string &query, size_t limit)
{
    std::vector<std::string> out;
    const std::string        q = squash(query);
    for (const FontEntry &f : all_fonts())
        if (q.empty() || squash(f.name).find(q) != std::string::npos)
            if (std::find(out.begin(), out.end(), f.name) == out.end()) {
                out.push_back(f.name);
                if (out.size() >= limit)
                    break;
            }
    std::sort(out.begin(), out.end());
    return out;
}

}} // namespace Slic3r::MiniMe
