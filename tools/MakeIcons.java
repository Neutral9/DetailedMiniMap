// Makes the map icons: dist/Textures/DetailedMiniMap/icons/Vanilla/<name>.dds (128 x 128 BGRA, full mip chain): a
// parchment-white silhouette in a dark outline, as the game's map markers - a Font Awesome 6 Free Solid glyph (the font SKSE
// Menu Framework ships; icons CC BY 4.0, fontawesome.com) or a drawn shape (the weapon, soul gem, arrow, lever).
//   java tools/MakeIcons.java "<path to fa-solid-900.ttf>" dist [<folder for PNG previews>]
// Any of the files can be replaced by an own DDS of any size (square, transparent background); a new folder next to
// these is a new style the menu offers.
import java.awt.*;
import java.awt.font.GlyphVector;
import java.awt.geom.*;
import java.awt.image.BufferedImage;
import java.io.*;
import java.nio.*;
import java.nio.file.*;

public class MakeIcons {
    record Icon(String name, int glyph, int r, int g, int b) {}

    static final Icon[] ICONS = {
        new Icon("enemy", 0xF54C, 235, 70, 55),
        new Icon("guard", 0xF505, 90, 150, 235),
        new Icon("npc", 0xF007, 215, 215, 215),
        new Icon("follower", 0xF007, 90, 205, 120),
        new Icon("creature", 0xF1B0, 190, 165, 130),
        new Icon("door", 0xF52B, 240, 150, 50),
        new Icon("food", 0xF6D7, 230, 190, 90),
        new Icon("potion", 0xF0C3, 215, 95, 225),
        new Icon("container", 0xF187, 195, 135, 75),
        new Icon("weapon", 0, 200, 210, 225),
        new Icon("armor", 0xF3ED, 140, 180, 220),
        new Icon("loot", 0xF51E, 245, 210, 90),
        new Icon("quest", 0x21, 255, 200, 60),
        new Icon("body", 0xF714, 175, 170, 160),
        new Icon("flora", 0xF06C, 120, 200, 90),
        new Icon("ore", 0xF3A5, 165, 180, 205),
        new Icon("chest", 0xF552, 230, 175, 60),
        new Icon("clutter", 0xE4CF, 150, 145, 135),
        new Icon("nirnroot", 0xF4D8, 110, 205, 240),
        new Icon("crimsonnirnroot", 0xF4D8, 225, 60, 80),
        new Icon("destination", 0xF276, 100, 235, 215),
        new Icon("animalpart", 0xF5D7, 225, 200, 170),
        new Icon("fish", 0xF578, 90, 180, 230),
        new Icon("critter", 0xF188, 200, 220, 120),
        new Icon("book", 0xF02D, 196, 140, 92),
        new Icon("note", 0xF15C, 226, 212, 170),
        new Icon("drink", 0xF72F, 176, 78, 104),
        new Icon("scroll", 0xF70E, 120, 170, 235),
        new Icon("key", 0xF084, 240, 205, 110),
        new Icon("soulgem", -2, 165, 110, 235),
        new Icon("valuable", 0xF70B, 250, 215, 95),
        new Icon("material", 0xE4E6, 205, 130, 85),
        new Icon("ammo", -3, 190, 205, 190),
        new Icon("lever", -4, 235, 140, 70),
        new Icon("trap", 0xF071, 235, 85, 60),
        new Icon("puzzle", 0xF12E, 120, 210, 190),
        new Icon("craft", 0xF6E3, 215, 165, 110),
        new Icon("bed", 0xF236, 150, 170, 225),
        new Icon("shrine", 0xF5A6, 150, 225, 245),
        new Icon("gather", 0xE589, 175, 200, 95),
        new Icon("portal", 0xF751, 175, 120, 250),
        new Icon("table", -5, 200, 160, 115),
        new Icon("seat", 0xF6C0, 185, 175, 140),
        new Icon("fishing", -6, 95, 195, 215),
        new Icon("dig", 0xF85E, 235, 190, 120),
        new Icon("custom", 0xF005, 255, 255, 255),  // the player's own categories: tinted with their colour
        new Icon("player", 0xF007, 255, 210, 90),  // the character (drawn upright; the map adds a pointer on its rim)
    };
    static final int S = 128;

    public static void main(String[] a) throws Exception {
        Font fa = Font.createFont(Font.TRUETYPE_FONT, new File(a[0]));
        Path icons = Paths.get(a[1], "Textures", "DetailedMiniMap", "icons");
        for (String style : new String[] { "Vanilla" }) {
            Path out = icons.resolve(style);
            Files.createDirectories(out);
            for (Icon icon : ICONS) {
                BufferedImage img = new BufferedImage(S, S, BufferedImage.TYPE_INT_ARGB);
                Graphics2D g = img.createGraphics();
                g.setRenderingHint(RenderingHints.KEY_ANTIALIASING, RenderingHints.VALUE_ANTIALIAS_ON);
                g.setRenderingHint(RenderingHints.KEY_STROKE_CONTROL, RenderingHints.VALUE_STROKE_PURE);
                Shape shape = icon.glyph < 0 ? drawn(icon.glyph) : icon.glyph != 0 ?
                    fa.deriveFont(100f).createGlyphVector(g.getFontRenderContext(), new String(Character.toChars(icon.glyph))).getOutline() :
                    sword();
                vanilla(g, icon, shape);
                g.dispose();
                writeDds(img, out.resolve(icon.name + ".dds"));
                if (a.length > 2) {  // previews
                    Files.createDirectories(Paths.get(a[2], style));
                    javax.imageio.ImageIO.write(img, "png", Paths.get(a[2], style, icon.name + ".png").toFile());
                }
                System.out.println(out.resolve(icon.name + ".dds"));
            }
            BufferedImage arrow = pointer();
            writeDds(arrow, out.resolve("pointer.dds"));
            if (a.length > 2) {
                javax.imageio.ImageIO.write(arrow, "png", Paths.get(a[2], style, "pointer.png").toFile());
            }
            System.out.println(out.resolve("pointer.dds"));
            for (boolean on : new boolean[] { false, true }) {
                String name = on ? "cursoron" : "cursor";
                BufferedImage ring = cursor(on);
                writeDds(ring, out.resolve(name + ".dds"));
                if (a.length > 2) {
                    javax.imageio.ImageIO.write(ring, "png", Paths.get(a[2], style, name + ".png").toFile());
                }
                System.out.println(out.resolve(name + ".dds"));
            }
        }
    }

    // the character's pointer, pointing up, turned by the map where the character faces. The texture's middle is the
    // character; it reaches 2.1 badge radii either side (Icons.cpp kPointerSpan), the character's icon drawn over it.
    // A parchment spearhead, its barbs swept back round the figure. The dark round them lies evenly: it turns with the pointer
    static BufferedImage pointer() {
        BufferedImage img = new BufferedImage(S, S, BufferedImage.TYPE_INT_ARGB);
        Graphics2D g = img.createGraphics();
        g.setRenderingHint(RenderingHints.KEY_ANTIALIASING, RenderingHints.VALUE_ANTIALIAS_ON);
        g.setRenderingHint(RenderingHints.KEY_STROKE_CONTROL, RenderingHints.VALUE_STROKE_PURE);
        double c = S / 2.0, r = c / 2.1;   // the badge's radius in this texture
        Path2D head = new Path2D.Double(), half = new Path2D.Double();  // the whole, its right (shaded) half
        {
            double tip = c - r * 1.90, notch = c - r * 1.16, bx = r * 1.06, by = c - r * 0.42;
            head.moveTo(c, tip);
            head.quadTo(c + r * 0.66, c - r * 1.24, c + bx, by);              // the right edge, out to the barb
            head.quadTo(c + r * 0.52, c - r * 0.98, c, notch);               // back round the figure
            head.quadTo(c - r * 0.52, c - r * 0.98, c - bx, by);
            head.quadTo(c - r * 0.66, c - r * 1.24, c, tip);
            half.moveTo(c, tip);
            half.quadTo(c + r * 0.66, c - r * 1.24, c + bx, by);
            half.quadTo(c + r * 0.52, c - r * 0.98, c, notch);
        }
        head.closePath();
        half.closePath();
        for (int i = 3; i > 0; i--) {  // a soft dark round it
            g.setColor(new Color(0, 0, 0, 34));
            g.fill(new BasicStroke(5f + 3f * i, BasicStroke.CAP_ROUND, BasicStroke.JOIN_ROUND).createStrokedShape(head));
        }
        g.setColor(new Color(24, 20, 14, 245));
        g.fill(new BasicStroke(7f, BasicStroke.CAP_ROUND, BasicStroke.JOIN_ROUND).createStrokedShape(head));
        float top = (float) (c - r * 1.9), low = (float) (c + r * (-0.4));
        g.setPaint(new GradientPaint(0, top, new Color(252, 246, 230), 0, low, new Color(206, 193, 162)));
        g.fill(head);
        g.setColor(new Color(60, 46, 26, 95));
        g.fill(half);  // two facets
        g.dispose();
        return img;
    }

    // the gamepad's cursor on the local map: a ring with four points on it, a dot in its middle; over an icon ("on") gold,
    // glowing, its middle left free for the icon. The ring's radius is half the texture / 1.6 (Icons.cpp kCursorSpan)
    static BufferedImage cursor(boolean on) {
        BufferedImage img = new BufferedImage(S, S, BufferedImage.TYPE_INT_ARGB);
        Graphics2D g = img.createGraphics();
        g.setRenderingHint(RenderingHints.KEY_ANTIALIASING, RenderingHints.VALUE_ANTIALIAS_ON);
        g.setRenderingHint(RenderingHints.KEY_STROKE_CONTROL, RenderingHints.VALUE_STROKE_PURE);
        double c = S / 2.0, r = c / 1.6;
        Area shape = new Area(new BasicStroke(6.5f).createStrokedShape(new Ellipse2D.Double(c - r, c - r, 2 * r, 2 * r)));
        for (int i = 0; i < 4; i++) {
            // a slender point across the ring: long outwards, short inwards
            Path2D point = new Path2D.Double();
            point.moveTo(c, c - r - 15);
            point.lineTo(c + 6.5, c - r);
            point.lineTo(c, c - r + 11);
            point.lineTo(c - 6.5, c - r);
            point.closePath();
            shape.add(new Area(AffineTransform.getRotateInstance(i * Math.PI / 2, c, c).createTransformedShape(point)));
        }
        if (!on) {
            shape.add(new Area(new Ellipse2D.Double(c - 4.5, c - 4.5, 9, 9)));
        } else {
            for (int w = 26; w >= 8; w -= 3) {  // the glow, thicker towards the ring
                g.setColor(new Color(255, 196, 70, 16));
                g.setStroke(new BasicStroke(w));
                g.draw(new Ellipse2D.Double(c - r, c - r, 2 * r, 2 * r));
            }
        }
        g.setColor(new Color(24, 20, 14, 225));  // a dark edge: seen on any ground
        g.fill(new BasicStroke(6.5f, BasicStroke.CAP_ROUND, BasicStroke.JOIN_ROUND).createStrokedShape(shape));
        Color top = on ? new Color(255, 232, 140) : new Color(250, 245, 230);
        Color bottom = on ? new Color(236, 168, 48) : new Color(206, 194, 166);
        g.setPaint(new GradientPaint(0, (float) (c - r), top, 0, (float) (c + r), bottom));
        g.fill(shape);
        g.dispose();
        return img;
    }

    // the glyph centred optically: between the outline's box and its ink's centre of mass (a paw's heavy pad, a
    // flask's wide bottom pull the eye), scaled to a_box px and to reach no farther than a_reach from the middle
    static Shape place(Shape a_shape, double a_box, double a_reach) {
        Rectangle2D b = a_shape.getBounds2D();
        double[] mass = centroid(a_shape);
        double cx = b.getCenterX() * 0.55 + mass[0] * 0.45, cy = b.getCenterY() * 0.55 + mass[1] * 0.45;
        double k = Math.min(a_box / Math.max(b.getWidth(), b.getHeight()), a_reach / farthest(a_shape, cx, cy));
        AffineTransform t = new AffineTransform();
        t.translate(S / 2.0, S / 2.0);
        t.scale(k, k);
        t.translate(-cx, -cy);
        return t.createTransformedShape(a_shape);
    }

    // Vanilla: as the game's own map markers - no badge, a parchment-white silhouette (the kind's colour only a
    // hint of it), a dark ink outline and a soft shadow under it
    static void vanilla(Graphics2D g, Icon icon, Shape shape) {
        Shape s = place(shape, 92, S / 2.0 - 12);
        double mix = icon.name.equals("enemy") || icon.name.equals("quest") ? 0.8 : 0.6;  // the kind's colour, plain to see (the ones to find at a glance the most)
        Color col = new Color((int) Math.round(232 + (icon.r - 232) * mix), (int) Math.round(226 + (icon.g - 226) * mix), (int) Math.round(208 + (icon.b - 208) * mix));
        BasicStroke edge = new BasicStroke(11, BasicStroke.CAP_ROUND, BasicStroke.JOIN_ROUND);
        Shape shadow = AffineTransform.getTranslateInstance(3, 4).createTransformedShape(s);
        g.setColor(new Color(0, 0, 0, 110));
        g.fill(edge.createStrokedShape(shadow));
        g.fill(shadow);
        g.setColor(new Color(24, 20, 14, 240));
        g.fill(edge.createStrokedShape(s));
        g.setColor(col);
        g.fill(s);
    }

    // the shapes the font lacks: a soul gem (a long cut crystal), an arrow, a lever on its base
    static Shape drawn(int which) {
        Area a = new Area();
        BasicStroke thick = new BasicStroke(9, BasicStroke.CAP_ROUND, BasicStroke.JOIN_ROUND), gap = new BasicStroke(3.4f, BasicStroke.CAP_BUTT, BasicStroke.JOIN_MITER);
        if (which == -2) {
            Path2D p = new Path2D.Double();
            double[][] at = { { 0, -46 }, { 21, -22 }, { 21, 20 }, { 0, 46 }, { -21, 20 }, { -21, -22 } };
            for (int i = 0; i < 6; i++) {
                if (i == 0) p.moveTo(at[i][0], at[i][1]); else p.lineTo(at[i][0], at[i][1]);
            }
            p.closePath();
            a.add(new Area(p));
            for (double[] l : new double[][] { { -21, -22, 0, -12 }, { 21, -22, 0, -12 }, { 0, -12, 0, 46 } }) {
                a.subtract(new Area(gap.createStrokedShape(new Line2D.Double(l[0], l[1], l[2], l[3]))));  // its facets
            }
        } else if (which == -3) {
            a.add(new Area(new BasicStroke(7, BasicStroke.CAP_BUTT, BasicStroke.JOIN_ROUND).createStrokedShape(new Line2D.Double(-30, 30, 26, -26))));
            Path2D head = new Path2D.Double();
            head.moveTo(44, -44); head.lineTo(33, -9); head.lineTo(9, -33); head.closePath();
            a.add(new Area(head));
            for (int i = 0; i < 3; i++) {  // the feathers
                double x = -22 - i * 9, y = 22 + i * 9;
                a.add(new Area(new BasicStroke(5.5f, BasicStroke.CAP_ROUND, BasicStroke.JOIN_ROUND).createStrokedShape(new Line2D.Double(x, y, x - 13, y))));
                a.add(new Area(new BasicStroke(5.5f, BasicStroke.CAP_ROUND, BasicStroke.JOIN_ROUND).createStrokedShape(new Line2D.Double(x, y, x, y + 13))));
            }
        } else if (which == -5) {  // a table
            a.add(new Area(new RoundRectangle2D.Double(-46, -24, 92, 15, 8, 8)));
            a.add(new Area(new Rectangle2D.Double(-36, -14, 11, 46)));
            a.add(new Area(new Rectangle2D.Double(25, -14, 11, 46)));
            a.add(new Area(new Rectangle2D.Double(-30, 6, 60, 8)));
        } else if (which == -6) {  // a hook on its line
            Path2D p = new Path2D.Double();
            p.moveTo(10, -26);
            p.lineTo(10, 16);
            p.curveTo(10, 46, -32, 46, -32, 14);
            a.add(new Area(thick.createStrokedShape(p)));
            Path2D barb = new Path2D.Double();
            barb.moveTo(-34, -6); barb.lineTo(-10, 16); barb.lineTo(-36, 20); barb.closePath();
            a.add(new Area(barb));
            Area eye = new Area(new Ellipse2D.Double(-1, -46, 22, 22));
            eye.subtract(new Area(new Ellipse2D.Double(5.5, -39.5, 9, 9)));
            a.add(eye);
        } else {
            a.add(new Area(new RoundRectangle2D.Double(-38, 20, 76, 20, 10, 10)));
            a.add(new Area(new Arc2D.Double(-22, 4, 44, 40, 0, 180, Arc2D.CHORD)));
            a.add(new Area(thick.createStrokedShape(new Line2D.Double(0, 14, 24, -28))));
            a.add(new Area(new Ellipse2D.Double(14, -48, 28, 28)));
        }
        return a;
    }

    // a sword along the diagonal, point up right, as one outline (centred like a glyph)
    static Shape sword() {
        Area a = new Area();
        double w = 11;
        // blade with its point
        Path2D blade = new Path2D.Double();
        double h = w / 2 / Math.sqrt(2);
        blade.moveTo(-8 - h, 8 - h);
        blade.lineTo(30 - h, -30 - h);
        blade.lineTo(40, -40);
        blade.lineTo(30 + h, -30 + h);
        blade.lineTo(-8 + h, 8 + h);
        blade.closePath();
        a.add(new Area(blade));
        BasicStroke round = new BasicStroke(9, BasicStroke.CAP_ROUND, BasicStroke.JOIN_ROUND);
        a.add(new Area(round.createStrokedShape(new Line2D.Double(-24, -6, 6, 24))));                        // guard
        a.add(new Area(new BasicStroke(8, BasicStroke.CAP_ROUND, BasicStroke.JOIN_ROUND).createStrokedShape(new Line2D.Double(-8, 8, -24, 24))));  // grip
        a.add(new Area(new Ellipse2D.Double(-37, 23, 14, 14)));                                             // pommel
        return a;
    }

    // the ink's centre of mass, from a fine raster of the shape
    static double[] centroid(Shape s) {
        Rectangle2D b = s.getBounds2D();
        int n = 400;
        double k = n / Math.max(b.getWidth(), b.getHeight());
        BufferedImage m = new BufferedImage(n + 2, n + 2, BufferedImage.TYPE_BYTE_GRAY);
        Graphics2D g = m.createGraphics();
        g.setRenderingHint(RenderingHints.KEY_ANTIALIASING, RenderingHints.VALUE_ANTIALIAS_ON);
        g.setColor(Color.WHITE);
        AffineTransform t = new AffineTransform();
        t.scale(k, k);
        t.translate(-b.getX(), -b.getY());
        g.fill(t.createTransformedShape(s));
        g.dispose();
        double sum = 0, sx = 0, sy = 0;
        for (int y = 0; y < m.getHeight(); y++) {
            for (int x = 0; x < m.getWidth(); x++) {
                double v = m.getRaster().getSample(x, y, 0) / 255.0;
                sum += v;
                sx += (x + 0.5) * v;
                sy += (y + 0.5) * v;
            }
        }
        return new double[] { b.getX() + sx / sum / k, b.getY() + sy / sum / k };
    }

    // how far the outline reaches from (cx, cy)
    static double farthest(Shape s, double cx, double cy) {
        double best = 0;
        double[] p = new double[6];
        for (PathIterator it = s.getPathIterator(null, 0.25); !it.isDone(); it.next()) {
            if (it.currentSegment(p) != PathIterator.SEG_CLOSE) {
                best = Math.max(best, Math.hypot(p[0] - cx, p[1] - cy));
            }
        }
        return best;
    }

    // uncompressed 32-bit BGRA DDS with every mip level (box filtered, straight alpha)
    static void writeDds(BufferedImage top, Path path) throws IOException {
        java.util.List<int[]> levels = new java.util.ArrayList<>();
        int w = top.getWidth();
        int[] px = top.getRGB(0, 0, w, w, null, 0, w);
        levels.add(px);
        while (w > 1) {
            int n = w / 2;
            int[] next = new int[n * n];
            for (int y = 0; y < n; y++) {
                for (int x = 0; x < n; x++) {
                    double sa = 0, sr = 0, sg = 0, sb = 0;
                    for (int j = 0; j < 2; j++) {
                        for (int i = 0; i < 2; i++) {
                            int p = px[(y * 2 + j) * w + x * 2 + i];
                            double al = (p >>> 24) / 255.0;
                            sa += al;
                            sr += ((p >> 16) & 255) * al;
                            sg += ((p >> 8) & 255) * al;
                            sb += (p & 255) * al;
                        }
                    }
                    int A = (int) Math.round(sa / 4 * 255);
                    int R = sa > 0 ? (int) Math.round(sr / sa) : 0, G = sa > 0 ? (int) Math.round(sg / sa) : 0, B = sa > 0 ? (int) Math.round(sb / sa) : 0;
                    next[y * n + x] = (A << 24) | (R << 16) | (G << 8) | B;
                }
            }
            px = next;
            w = n;
            levels.add(px);
        }
        int size = top.getWidth();
        ByteBuffer h = ByteBuffer.allocate(128).order(ByteOrder.LITTLE_ENDIAN);
        h.putInt(0x20534444);                      // "DDS "
        h.putInt(124);                             // header size
        h.putInt(0x1 | 0x2 | 0x4 | 0x8 | 0x1000 | 0x20000);  // caps, height, width, pitch, pixel format, mip count
        h.putInt(size).putInt(size).putInt(size * 4).putInt(0).putInt(levels.size());
        for (int i = 0; i < 11; i++) h.putInt(0);
        h.putInt(32).putInt(0x41).putInt(0).putInt(32);  // pixel format: RGB + alpha, 32 bit
        h.putInt(0x00FF0000).putInt(0x0000FF00).putInt(0x000000FF).putInt(0xFF000000);
        h.putInt(0x1000 | 0x8 | 0x400000);         // texture, complex, mipmap
        h.putInt(0).putInt(0).putInt(0).putInt(0);
        try (OutputStream o = new BufferedOutputStream(Files.newOutputStream(path))) {
            o.write(h.array());
            for (int[] level : levels) {
                ByteBuffer b = ByteBuffer.allocate(level.length * 4).order(ByteOrder.LITTLE_ENDIAN);
                for (int p : level) b.putInt(p);  // ARGB int little endian = B G R A bytes
                o.write(b.array());
            }
        }
    }
}
