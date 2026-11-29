#include "graph_effect.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "ring_angles.h"
#include "ring_heights.h"
#include "spatial_effect.h"

typedef struct {
    uint8_t start, end, ring, first, last;
} graph_arc_t;

typedef struct {
    uint8_t ring, pixel;
} graph_pixel_t;

#include "ring_topology_data.h"

enum { ECHO_COUNT = 3, SPARK_COUNT = 8, REVERSE = 0x80, NO_DISTANCE = 1000, SOUND_HISTORY = 64 };

typedef struct {
    unsigned surface, origin, exits;
    unsigned distance[NODE_COUNT];
    float age, brightness;
} echo_t;

typedef struct {
    uint8_t surface, count, path[3];
    float distance, speed;
} spark_t;

static struct {
    graph_effect_kind_t kind;
    uint32_t random;
    unsigned frame, face, next_echo, next_spark;
    float sound, accent, fill, inside, phase, spawn, embers;
    echo_t echoes[ECHO_COUNT];
    spark_t sparks[SPARK_COUNT];
    uint8_t bands[AUDIO_BANDS];
    uint8_t trace[GRAPH_RINGS][GRAPH_PIXELS];
    uint8_t links[SURFACE_COUNT][ARC_COUNT];
    uint8_t history[SOUND_HISTORY];
    uint8_t history_color[SOUND_HISTORY];
    unsigned write_head, route_surface, route_claps;
    uint8_t route[2];
    bool turn_at_node;
    float travel, pending_impact;
} effect;

static unsigned random_value(void)
{
    effect.random ^= effect.random << 13;
    effect.random ^= effect.random >> 17;
    effect.random ^= effect.random << 5;
    return effect.random;
}

static unsigned arc_length(const graph_arc_t *arc)
{
    return 1 + abs((int)arc->last - arc->first);
}

static graph_pixel_t arc_pixel(const graph_arc_t *arc, unsigned offset)
{
    const int step = arc->last < arc->first ? -1 : 1;
    return (graph_pixel_t){arc->ring, arc->first + step * (int)offset};
}

typedef struct {
    unsigned red, green, blue, weight;
    ws2815_pixel_t strongest;
} junction_color_t;

static void add_ray(junction_color_t *node, ws2815_pixel_t pixel)
{
    const unsigned weight = pixel.red + pixel.green + pixel.blue;
    const ws2815_pixel_t strongest = node->strongest;
    if (weight > (unsigned)(strongest.red + strongest.green + strongest.blue)) {
        node->strongest = pixel;
    }
    node->red += pixel.red * weight;
    node->green += pixel.green * weight;
    node->blue += pixel.blue * weight;
    node->weight += weight;
}

static ws2815_pixel_t join_color(junction_color_t node)
{
    if (node.weight == 0) {
        return (ws2815_pixel_t){0};
    }
    return (ws2815_pixel_t){
        (2 * node.strongest.red + node.red / node.weight) / 3,
        (2 * node.strongest.green + node.green / node.weight) / 3,
        (2 * node.strongest.blue + node.blue / node.weight) / 3,
    };
}

static ws2815_pixel_t blend_ray(ws2815_pixel_t ray, ws2815_pixel_t neighbor)
{
    return (ws2815_pixel_t){
        (3 * ray.red + neighbor.red) / 4,
        (3 * ray.green + neighbor.green) / 4,
        (3 * ray.blue + neighbor.blue) / 4,
    };
}

void graph_join_frame(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS], bool smooth_rays)
{
    ws2815_pixel_t junctions[SURFACE_COUNT][NODE_COUNT];
    for (unsigned surface = 0; surface < SURFACE_COUNT; ++surface) {
        junction_color_t nodes[NODE_COUNT] = {0};
        for (unsigned i = 0; i < ARC_COUNT; ++i) {
            const graph_arc_t *arc = &GRAPH_ARCS[surface][i];
            const unsigned last = arc_length(arc) - 1;
            const graph_pixel_t first_ray = arc_pixel(arc, 0);
            const graph_pixel_t last_ray = arc_pixel(arc, last);
            ws2815_pixel_t *first = &frame[arc->ring][first_ray.pixel];
            ws2815_pixel_t *end = &frame[arc->ring][last_ray.pixel];
            if (smooth_rays) {
                *first = blend_ray(*first, frame[arc->ring][arc_pixel(arc, 1).pixel]);
                *end = blend_ray(*end, frame[arc->ring][arc_pixel(arc, last - 1).pixel]);
            }
            add_ray(&nodes[arc->start], *first);
            add_ray(&nodes[arc->end], *end);
        }
        for (unsigned node = 0; node < NODE_COUNT; ++node) {
            junctions[surface][node] = join_color(nodes[node]);
        }
    }
    for (unsigned surface = 0; surface < SURFACE_COUNT; ++surface) {
        for (unsigned node = 0; node < NODE_COUNT; ++node) {
            const graph_pixel_t center = GRAPH_CENTERS[surface][node];
            if (center.ring == UINT8_MAX) {
                continue;
            }
            ws2815_pixel_t *pixel = &frame[center.ring][center.pixel];
            const ws2815_pixel_t color = junctions[surface][node];
            // The outer cyan center and one inner ray share the address.
            if (surface == SURFACE_OUTER && node == NODE_CYAN) {
                if (color.red + color.green + color.blue > pixel->red + pixel->green + pixel->blue) {
                    *pixel = color;
                }
            } else {
                *pixel = color;
            }
        }
    }
}

static float clamp(float value)
{
    return fminf(1.0f, fmaxf(0.0f, value));
}

static float glow(float distance, float width)
{
    const float level = clamp(1.0f - fabsf(distance) / width);
    return level * (2.0f - level);
}

static void light(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS], graph_pixel_t p,
                  float red, float green, float blue)
{
    ws2815_pixel_t *pixel = &frame[p.ring][p.pixel];
    // The installed strips swap red and green relative to the driver.
    pixel->red = (uint8_t)fminf(255.0f, pixel->red + green);
    pixel->green = (uint8_t)fminf(255.0f, pixel->green + red);
    pixel->blue = (uint8_t)fminf(255.0f, pixel->blue + blue);
}

static void start_echo(float strength)
{
    echo_t *echo = &effect.echoes[effect.next_echo];
    effect.next_echo = (effect.next_echo + 1) % ECHO_COUNT;
    *echo = (echo_t){.surface = random_value() % SURFACE_COUNT,
                     .origin = random_value() % NODE_COUNT, .brightness = strength};
    const graph_arc_t *arcs = GRAPH_ARCS[echo->surface];
    unsigned outgoing[ARC_COUNT];
    unsigned count = 0;
    for (unsigned a = 0; a < ARC_COUNT; ++a) {
        if (arcs[a].start == echo->origin || arcs[a].end == echo->origin) {
            outgoing[count++] = a;
        }
    }
    const unsigned first = random_value() % count;
    const unsigned second = (first + 1 + random_value() % (count - 1)) % count;
    echo->exits = (1U << outgoing[first]) | (1U << outgoing[second]);
    for (unsigned node = 0; node < NODE_COUNT; ++node) {
        echo->distance[node] = NO_DISTANCE;
    }
    echo->distance[echo->origin] = 0;
    unsigned visited = 0;
    for (unsigned i = 0; i < NODE_COUNT; ++i) {
        unsigned node = NODE_COUNT;
        for (unsigned candidate = 0; candidate < NODE_COUNT; ++candidate) {
            if (!(visited & (1U << candidate)) &&
                (node == NODE_COUNT || echo->distance[candidate] < echo->distance[node])) {
                node = candidate;
            }
        }
        visited |= 1U << node;
        for (unsigned a = 0; a < ARC_COUNT; ++a) {
            const graph_arc_t *arc = &arcs[a];
            if ((arc->start != node && arc->end != node) ||
                (node == echo->origin && !(echo->exits & (1U << a)))) {
                continue;
            }
            const unsigned next = arc->start == node ? arc->end : arc->start;
            const unsigned arrival = echo->distance[node] + arc_length(arc) + 1;
            if (arrival < echo->distance[next]) {
                echo->distance[next] = arrival;
            }
        }
    }
}

static float echo_intensity(const echo_t *echo, unsigned distance)
{
    return echo->brightness * glow(echo->age - distance, 9.0f) / (1.0f + distance * 0.027f);
}

static void render_echo(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    for (unsigned i = 0; i < ECHO_COUNT; ++i) {
        const echo_t *echo = &effect.echoes[i];
        if (echo->brightness == 0.0f) {
            continue;
        }
        const graph_arc_t *arcs = GRAPH_ARCS[echo->surface];
        for (unsigned a = 0; a < ARC_COUNT; ++a) {
            const graph_arc_t *arc = &arcs[a];
            const bool initial = echo->exits & (1U << a);
            const unsigned start = !initial && arc->start == echo->origin ?
                                    NO_DISTANCE : echo->distance[arc->start];
            const unsigned end = !initial && arc->end == echo->origin ?
                                  NO_DISTANCE : echo->distance[arc->end];
            const unsigned length = arc_length(arc);
            for (unsigned k = 0; k < length; ++k) {
                const unsigned forward = start + k + 1;
                const unsigned backward = end + length - k;
                const unsigned distance = forward < backward ? forward : backward;
                const float level = echo_intensity(echo, distance);
                const float white = 1.0f / (1.0f + distance * 0.050f);
                light(frame, arc_pixel(arc, k), 125.0f * level * white,
                      (16.0f + 110.0f * white) * level, 141.0f * level);
            }
        }
    }
}

static void render_face(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    static const uint8_t palette[4][3] = {{12, 100, 120}, {103, 44, 10}, {90, 22, 124}, {15, 109, 54}};
    for (unsigned surface = 0; surface < SURFACE_COUNT; ++surface) {
        const float opacity = surface == SURFACE_INNER ? effect.inside : 1.0f - effect.inside;
        const uint8_t *color = palette[(effect.face + surface) % 4];
        const uint8_t *face = GRAPH_FACES[surface][effect.face];
        unsigned offset = 0;
        unsigned length = 0;
        for (unsigned a = 0; a < 3; ++a) {
            length += arc_length(&GRAPH_ARCS[surface][face[a]]);
        }
        const float head = fminf(1.0f, effect.fill) * length;
        const float fade = clamp((1.42f - effect.fill) * 6.0f);
        for (unsigned a = 0; a < 3; ++a) {
            const graph_arc_t *arc = &GRAPH_ARCS[surface][face[a]];
            for (unsigned k = 0; k < arc_length(arc); ++k, ++offset) {
                const float lit = clamp((head - offset) * 0.55f);
                const float edge = glow(head - offset, 7.0f);
                const float value = opacity * fade * lit * (0.57f + 0.43f * edge);
                light(frame, arc_pixel(arc, k), color[0] * value, color[1] * value, color[2] * value);
            }
        }
    }
}

static void render_poles(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    const float meeting = -0.28f + 0.72f * effect.fill;
    const float brightness = 0.18f + 0.82f * clamp(effect.fill + 0.24f * effect.accent);
    const float progress = fminf(1.0f, effect.phase / 0.69f);
    const float top = 1.12f + (meeting - 1.12f) * progress;
    const float bottom = -1.12f + (meeting + 1.12f) * progress;
    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        for (unsigned pixel = 0; pixel < GRAPH_PIXELS; ++pixel) {
            const graph_pixel_t p = {ring, pixel};
            const float height = RING_HEIGHTS[ring][pixel] / (float)OUTER_RADIUS;
            if (effect.phase < 0.77f) {
                const float width = 0.17f + 0.16f * effect.fill;
                const float fade = brightness * clamp((0.77f - effect.phase) / 0.10f);
                const float cyan = glow(height - top, width) * fade;
                const float amber = glow(height - bottom, width) * fade;
                light(frame, p, 6.0f * cyan + 115.0f * amber,
                      88.0f * cyan + 51.0f * amber, 132.0f * cyan + 5.0f * amber);
            }
            if (ring == 2) {
                const float azimuth = (RING_ANGLES[ring][pixel] & 0x7fff) / 32768.0f;
                const float spread = fminf(azimuth, 1.0f - azimuth);
                if (effect.phase >= 0.69f) {
                    const float age = (effect.phase - 0.69f) / 0.31f;
                    const float wave = glow(spread - age * 0.62f, 0.14f) * (1.0f - age) * brightness;
                    light(frame, p, 102.0f * wave, 64.0f * wave, 132.0f * wave);
                }
                if (effect.accent > 0.03f) {
                    const float flash = glow(spread - effect.travel, 0.18f) * effect.accent;
                    light(frame, p, 148.0f * flash, 124.0f * flash, 158.0f * flash);
                }
            }
        }
    }
}

static void render_breath(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    const float dx = 0.82f * cosf(effect.travel);
    const float dy = 0.82f * sinf(effect.travel);
    const float quiet = 1.0f - 0.30f * effect.fill;
    for (unsigned surface = 0; surface < SURFACE_COUNT; ++surface) {
        bool drawn[GRAPH_RINGS][GRAPH_PIXELS] = {0};
        const bool outer = surface == SURFACE_OUTER;
        const float body = outer ? effect.fill : 1.0f - effect.fill;
        const float outline = outer ? 1.0f : 0.0f;
        const float inner_outline = outer ? 0.0f : 1.0f;
        const float density = body * (outer ? 0.25f + 0.75f * body : body);
        for (unsigned a = 0; a < ARC_COUNT; ++a) {
            const graph_arc_t *arc = &GRAPH_ARCS[surface][a];
            const spatial_point_t *points = spatial_ring_points(arc->ring);
            for (unsigned k = 0; k < arc_length(arc); ++k) {
                const graph_pixel_t p = arc_pixel(arc, k);
                if (drawn[p.ring][p.pixel]) {
                    continue;
                }
                drawn[p.ring][p.pixel] = true;
                const spatial_point_t point = points[p.pixel];
                const float azimuth = dx * point.x + dy * point.y;
                const float crest = glow(azimuth + 0.54f * point.z - 0.56f, 0.34f) * quiet;
                const float height = RING_HEIGHTS[p.ring][p.pixel] / (float)OUTER_RADIUS;
                const float ripple = glow(height + 1.0f - effect.phase, 0.27f) * effect.accent;
                const float level = density * (0.42f + 0.14f * height);
                const float warm = outer ? 1.0f : 0.25f;
                light(frame, p, 3.0f * outline + 9.0f * level * warm + 11.0f * ripple + 1.8f * crest * outline,
                      outline + inner_outline + 8.0f * level + 14.0f * ripple + 1.1f * crest,
                      outline + 2.0f * inner_outline + 15.0f * level + 21.0f * ripple +
                      (outer ? 0.5f : 2.0f) * crest);
            }
        }
    }
}

static void start_spark(void)
{
    spark_t *spark = &effect.sparks[effect.next_spark];
    effect.next_spark = (effect.next_spark + 1) % SPARK_COUNT;
    const unsigned surface = random_value() % SURFACE_COUNT;
    const unsigned face = random_value() % (FACE_COUNT / 2);
    const uint8_t *top = GRAPH_FACES[surface][face];
    const uint8_t *bottom = GRAPH_FACES[surface][face + FACE_COUNT / 2];
    const bool from_first_ring = (random_value() & 1U) != 0;
    const bool switch_ring = (random_value() & 3U) != 0;
    *spark = (spark_t){.surface = surface, .count = switch_ring ? 3 : 2,
                        .speed = 1.15f + (random_value() % 100) * 0.012f};
    if (from_first_ring) {
        spark->path[0] = top[0];
        spark->path[1] = switch_ring ? top[1] : (bottom[0] | REVERSE);
        spark->path[2] = bottom[2];
    } else {
        spark->path[0] = top[2] | REVERSE;
        spark->path[1] = switch_ring ? (top[1] | REVERSE) : bottom[2];
        spark->path[2] = bottom[0] | REVERSE;
    }
}

static unsigned spark_length(const spark_t *spark)
{
    unsigned length = 0;
    for (unsigned a = 0; a < spark->count; ++a) {
        length += arc_length(&GRAPH_ARCS[spark->surface][spark->path[a] & ~REVERSE]);
    }
    return length;
}

static void render_sparks(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    for (unsigned i = 0; i < SPARK_COUNT; ++i) {
        const spark_t *spark = &effect.sparks[i];
        unsigned offset = 0;
        for (unsigned a = 0; a < spark->count; ++a) {
            const uint8_t instruction = spark->path[a];
            const graph_arc_t *arc = &GRAPH_ARCS[spark->surface][instruction & ~REVERSE];
            const unsigned length = arc_length(arc);
            for (unsigned k = 0; k < length; ++k, ++offset) {
                const float behind = spark->distance - offset;
                if (behind < 0.0f || behind >= 9.0f) {
                    continue;
                }
                const float level = 1.0f - behind / 9.0f;
                const unsigned index = instruction & REVERSE ? length - 1 - k : k;
                light(frame, arc_pixel(arc, index), 147.0f * level,
                      94.0f * level * level, 22.0f * level * level);
            }
        }
    }
    for (unsigned surface = 0; surface < SURFACE_COUNT; ++surface) {
        for (unsigned a = 0; a < ARC_COUNT; ++a) {
            const graph_arc_t *arc = &GRAPH_ARCS[surface][a];
            if (arc->start != NODE_BOTTOM && arc->end != NODE_BOTTOM) {
                continue;
            }
            const graph_pixel_t p = arc_pixel(arc, arc->start == NODE_BOTTOM ? 0 : arc_length(arc) - 1);
            const float flicker = 0.65f + 0.35f * sinf(effect.frame * 0.41f + a * 2.4f);
            light(frame, p, 39.0f * effect.embers * flicker, 9.0f * effect.embers * flicker, 0.0f);
        }
    }
}

static const graph_arc_t *route_arc(uint8_t route)
{
    return &GRAPH_ARCS[effect.route_surface][route & ~REVERSE];
}

static graph_pixel_t route_pixel(uint8_t route, unsigned step)
{
    const graph_arc_t *arc = route_arc(route);
    return arc_pixel(arc, route & REVERSE ? arc_length(arc) - 1 - step : step);
}

static unsigned route_end(uint8_t route)
{
    const graph_arc_t *arc = route_arc(route);
    return route & REVERSE ? arc->start : arc->end;
}

static unsigned outgoing_routes(unsigned node, uint8_t routes[ARC_COUNT])
{
    const graph_arc_t *arcs = GRAPH_ARCS[effect.route_surface];
    unsigned count = 0;
    for (unsigned a = 0; a < ARC_COUNT; ++a) {
        if (arcs[a].start == node) {
            routes[count++] = a;
        } else if (arcs[a].end == node) {
            routes[count++] = a | REVERSE;
        }
    }
    return count;
}

static uint8_t next_thread(uint8_t incoming, bool switch_ring)
{
    uint8_t routes[ARC_COUNT];
    const unsigned count = outgoing_routes(route_end(incoming), routes);
    const unsigned offset = random_value() % count;
    const unsigned ring = route_arc(incoming)->ring;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t candidate = routes[(i + offset) % count];
        if (candidate != (incoming ^ REVERSE) && (route_arc(candidate)->ring != ring) == switch_ring) {
            return candidate;
        }
    }
    return routes[offset];
}

static void tick_weave(void)
{
    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        for (unsigned pixel = 0; pixel < GRAPH_PIXELS; ++pixel) {
            effect.trace[ring][pixel] = effect.trace[ring][pixel] * 245U / 256U;
        }
    }
    const unsigned steps = effect.sound > 0.37f ? 3 : 2;
    for (unsigned i = 0; i < steps; ++i) {
        uint8_t route = effect.route[0];
        if (effect.travel >= arc_length(route_arc(route))) {
            const bool cross = effect.turn_at_node || random_value() % 3 == 0;
            route = next_thread(route, cross);
            effect.route[0] = route;
            effect.travel = 0.0f;
            effect.turn_at_node = false;
        }
        const graph_pixel_t p = route_pixel(route, (unsigned)effect.travel);
        effect.trace[p.ring][p.pixel] = 255 - (steps - 1 - i) * 37;
        effect.travel += 1.0f;
    }
}

static void render_weave(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    static const uint8_t colors[][3] = {{14, 83, 131}, {121, 29, 95}, {19, 120, 73}};
    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        for (unsigned i = 0; i < GRAPH_PIXELS; ++i) {
            const float value = effect.trace[ring][i] / 255.0f;
            const float shine = clamp((value - 0.78f) * 3.8f) * 35.0f;
            light(frame, (graph_pixel_t){ring, i}, colors[ring][0] * value + shine,
                  colors[ring][1] * value + shine, colors[ring][2] * value + shine);
        }
    }
}

static void render_eclipse(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    const float dx = 0.85f * cosf(effect.phase);
    const float dy = 0.85f * sinf(effect.phase);
    const float edge = 0.48f - 0.68f * effect.fill;
    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        const spatial_point_t *points = spatial_ring_points(ring);
        for (unsigned i = 0; i < GRAPH_PIXELS; ++i) {
            const float distance = dx * points[i].x + dy * points[i].y + 0.53f * points[i].z - edge;
            const float corona = glow(distance, 0.115f);
            const float sun = clamp(distance * 2.0f);
            const float white = effect.accent * corona * 68.0f;
            light(frame, (graph_pixel_t){ring, i}, 28.0f * sun + 125.0f * corona + white,
                  12.0f * sun + 62.0f * corona + white, 3.0f * sun + 9.0f * corona + white);
        }
    }
}

static void add_constellation(void)
{
    const unsigned start = random_value() % (SURFACE_COUNT * ARC_COUNT);
    for (unsigned i = 0; i < SURFACE_COUNT * ARC_COUNT; ++i) {
        const unsigned edge = (start + i) % (SURFACE_COUNT * ARC_COUNT);
        uint8_t *life = &effect.links[edge / ARC_COUNT][edge % ARC_COUNT];
        if (*life == 0) {
            *life = 100;
            return;
        }
    }
    effect.links[start / ARC_COUNT][start % ARC_COUNT] = 100;
}

static void render_constellations(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    for (unsigned surface = 0; surface < SURFACE_COUNT; ++surface) {
        for (unsigned i = 0; i < ARC_COUNT; ++i) {
            const graph_arc_t *arc = &GRAPH_ARCS[surface][i];
            const unsigned length = arc_length(arc);
            const float phase = 0.12f * effect.frame + 2.7f * i + surface;
            const float star = 0.25f + 0.75f * (0.5f + 0.5f * sinf(phase));
            const unsigned middle = 4 + (i * 11 + surface * 7) % (length - 8);
            light(frame, arc_pixel(arc, middle), 27.0f * star, 31.0f * star, 54.0f * star);
            light(frame, arc_pixel(arc, 0), 11.0f * star, 15.0f * star, 22.0f * star);
            const unsigned life = effect.links[surface][i];
            if (life == 0) {
                continue;
            }
            const float length_fraction = clamp((100.0f - life) / 12.0f);
            const float fade = clamp(life / 36.0f);
            for (unsigned k = 0; k < length; ++k) {
                const float value = fade * clamp(length_fraction * length - k);
                light(frame, arc_pixel(arc, k), 14.0f * value, 49.0f * value, 91.0f * value);
            }
        }
    }
}

static const uint8_t BAND_COLORS[AUDIO_BANDS][3] = {{150, 66, 7}, {8, 122, 116}, {116, 17, 142}};

static void render_compass(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    const float dx = cosf(effect.phase);
    const float dy = sinf(effect.phase);
    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        const spatial_point_t *points = spatial_ring_points(ring);
        for (unsigned i = 0; i < GRAPH_PIXELS; ++i) {
            const graph_pixel_t p = {ring, i};
            const float height = RING_HEIGHTS[ring][i] / (float)OUTER_RADIUS;
            const float sweep = 0.70f + 0.30f * (points[i].x * dx + points[i].y * dy);
            for (unsigned band = 0; band < AUDIO_BANDS; ++band) {
                const float level = effect.bands[band] / 255.0f;
                const float center = (band - 1.0f) * 0.79f;
                const float palette = glow(height - center, 0.33f + 0.37f * level);
                const float amount = palette * (0.035f + 0.91f * level) * sweep;
                light(frame, p, BAND_COLORS[band][0] * amount, BAND_COLORS[band][1] * amount,
                      BAND_COLORS[band][2] * amount);
            }
        }
    }
}

static void render_imprint(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        for (unsigned i = 0; i < GRAPH_PIXELS; ++i) {
            const unsigned angle = (uint16_t)(RING_ANGLES[ring][i] + ring * 10923U);
            const unsigned age = angle * SOUND_HISTORY / 65536;
            const unsigned slot = (effect.write_head + SOUND_HISTORY - 1 - age) % SOUND_HISTORY;
            const float fade = 1.0f - age / (float)SOUND_HISTORY;
            const float amount = (effect.history[slot] / 255.0f) * fade * fade;
            const uint8_t *color = BAND_COLORS[effect.history_color[slot]];
            const float head = ((effect.frame + age) % SOUND_HISTORY < 2) ? 0.10f : 0.0f;
            light(frame, (graph_pixel_t){ring, i}, color[0] * amount + 16.0f * head,
                  color[1] * amount + 37.0f * head, color[2] * amount + 60.0f * head);
        }
    }
}

static void pendulum_routes(unsigned pivot)
{
    uint8_t routes[ARC_COUNT];
    const unsigned count = outgoing_routes(pivot, routes);
    const unsigned start = random_value() % count;
    effect.route[0] = routes[start];
    for (unsigned i = 1; i < count; ++i) {
        const uint8_t candidate = routes[(start + i) % count];
        if (route_arc(candidate)->ring != route_arc(effect.route[0])->ring) {
            effect.route[1] = candidate;
            break;
        }
    }
}

static void tick_pendulum(void)
{
    const float next = effect.phase + 0.099f + 0.018f * effect.sound;
    if (effect.turn_at_node &&
        ((effect.phase < 1.571f && next >= 1.571f) || (effect.phase < 4.712f && next >= 4.712f))) {
        const unsigned side = next < 3.142f ? 0 : 1;
        pendulum_routes(route_end(effect.route[side]));
        effect.turn_at_node = false;
        effect.phase = 0.0f;
        effect.fill = 0.86f;
        return;
    }
    effect.phase = next >= 6.2831853f ? next - 6.2831853f : next;
    effect.fill = effect.turn_at_node ? 1.0f : 0.52f + (effect.fill - 0.52f) * 0.992f;
}

static void render_pendulum(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    const float travel = sinf(effect.phase) * effect.fill;
    const float direction = cosf(effect.phase);
    const float tail = 0.26f * direction;
    for (unsigned side = 0; side < 2; ++side) {
        const uint8_t route = effect.route[side];
        const unsigned length = arc_length(route_arc(route));
        for (unsigned i = 0; i < length; ++i) {
            const float p = (side == 0 ? 1.0f : -1.0f) * i / (length - 1);
            const float core = glow(p - travel, 0.19f);
            const float trace = glow(p - travel + tail, 0.23f) * (1.0f - core);
            light(frame, route_pixel(route, i), 116.0f * core + 20.0f * trace,
                  143.0f * core + 75.0f * trace, 155.0f * core + 99.0f * trace);
        }
    }
}

void graph_effect_reset(graph_effect_kind_t kind, uint32_t seed)
{
    memset(&effect, 0, sizeof(effect));
    effect.kind = kind;
    effect.random = seed ? seed : 1;
    if (kind == GRAPH_ECHO) {
        start_echo(0.55f);
    } else if (kind == GRAPH_SPARKS) {
        start_spark();
    } else if (kind == GRAPH_WEAVE) {
        effect.route_surface = random_value() % SURFACE_COUNT;
        effect.route[0] = random_value() % ARC_COUNT;
    } else if (kind == GRAPH_CONSTELLATIONS) {
        add_constellation();
    } else if (kind == GRAPH_PENDULUM) {
        effect.route_surface = random_value() % SURFACE_COUNT;
        effect.fill = 0.52f;
        pendulum_routes(NODE_BOTTOM);
    }
}

void graph_effect_accent(uint8_t strength)
{
    effect.accent = fmaxf(effect.accent, 0.55f + 0.45f * clamp(strength / 64.0f));
    switch (effect.kind) {
    case GRAPH_ECHO:
        start_echo(effect.accent);
        break;
    case GRAPH_FACES_EFFECT:
        effect.inside = fmaxf(effect.inside, 0.30f);
        break;
    case GRAPH_BREATH:
        effect.phase = 0.0f;
        break;
    case GRAPH_SPARKS:
        start_spark();
        break;
    case GRAPH_POLES:
        effect.travel = 0.0f;
        break;
    case GRAPH_ECLIPSE:
    case GRAPH_COMPASS:
        break;
    case GRAPH_WEAVE:
        effect.turn_at_node = true;
        break;
    case GRAPH_CONSTELLATIONS:
        add_constellation();
        break;
    case GRAPH_IMPRINT:
        effect.pending_impact = effect.accent;
        break;
    case GRAPH_PENDULUM:
        effect.fill = clamp(effect.fill + 0.22f * effect.accent);
        if (++effect.route_claps >= 3) {
            effect.route_claps = 0;
            effect.turn_at_node = true;
        }
        break;
    }
}

void graph_effect_tick(uint8_t sound, const uint8_t bands[AUDIO_BANDS])
{
    ++effect.frame;
    effect.sound += (sound / 255.0f - effect.sound) * 0.095f;
    effect.accent *= 0.90f;
    switch (effect.kind) {
    case GRAPH_ECHO:
        for (unsigned i = 0; i < ECHO_COUNT; ++i) {
            effect.echoes[i].age += 1.8f + 1.2f * effect.sound;
            if (effect.echoes[i].age > 130.0f) {
                effect.echoes[i].brightness = 0.0f;
            }
        }
        if (effect.frame % 105 == 0) {
            start_echo(0.38f);
        }
        break;
    case GRAPH_FACES_EFFECT:
        effect.fill += 0.023f + 0.018f * effect.sound;
        effect.inside += (clamp(effect.accent * 2.4f) - effect.inside) * 0.19f;
        if (effect.fill >= 1.42f) {
            effect.face = (effect.face + 1) % FACE_COUNT;
            effect.fill = 0.0f;
        }
        break;
    case GRAPH_POLES: {
        const float level = clamp((effect.sound - 0.055f) / 0.945f);
        const float target = sqrtf(level);
        effect.fill += (target - effect.fill) * (target > effect.fill ? 0.32f : 0.14f);
        effect.phase += 0.009f + 0.040f * effect.fill + 0.020f * effect.accent;
        effect.travel += 0.052f;
        if (effect.phase >= 1.0f) {
            effect.phase -= 1.0f;
        }
        break;
    }
    case GRAPH_BREATH:
        effect.fill += (effect.sound - effect.fill) * (effect.sound > effect.fill ? 0.063f : 0.026f);
        effect.phase += 0.13f;
        effect.travel += 0.036f;
        if (effect.travel >= 6.2831853f) {
            effect.travel -= 6.2831853f;
        }
        break;
    case GRAPH_SPARKS:
        effect.embers *= 0.955f;
        for (unsigned i = 0; i < SPARK_COUNT; ++i) {
            spark_t *spark = &effect.sparks[i];
            if (spark->count != 0) {
                spark->distance += spark->speed;
                if (spark->distance >= spark_length(spark) + 8) {
                    spark->count = 0;
                    effect.embers = fminf(1.0f, effect.embers + 0.45f);
                }
            }
        }
        effect.spawn += 0.035f + 0.28f * effect.sound;
        if (effect.spawn >= 1.0f) {
            effect.spawn -= 1.0f;
            start_spark();
        }
        break;
    case GRAPH_WEAVE:
        tick_weave();
        break;
    case GRAPH_ECLIPSE:
        effect.fill += (effect.sound - effect.fill) * 0.043f;
        effect.phase += 0.031f + 0.045f * effect.sound;
        if (effect.phase >= 6.2831853f) {
            effect.phase -= 6.2831853f;
        }
        break;
    case GRAPH_CONSTELLATIONS:
        for (unsigned surface = 0; surface < SURFACE_COUNT; ++surface) {
            for (unsigned i = 0; i < ARC_COUNT; ++i) {
                if (effect.links[surface][i] != 0) {
                    --effect.links[surface][i];
                }
            }
        }
        if (effect.frame % 83 == 0) {
            add_constellation();
        }
        break;
    case GRAPH_COMPASS:
        memcpy(effect.bands, bands, sizeof(effect.bands));
        effect.phase += 0.055f;
        if (effect.phase >= 6.2831853f) {
            effect.phase -= 6.2831853f;
        }
        break;
    case GRAPH_IMPRINT: {
        unsigned dominant = 0;
        for (unsigned band = 1; band < AUDIO_BANDS; ++band) {
            if (bands[band] > bands[dominant]) {
                dominant = band;
            }
        }
        effect.history[effect.write_head] =
            (uint8_t)fmaxf(effect.pending_impact * 255.0f, sound);
        effect.history_color[effect.write_head] = dominant;
        effect.write_head = (effect.write_head + 1) % SOUND_HISTORY;
        effect.pending_impact = 0.0f;
        break;
    }
    case GRAPH_PENDULUM:
        tick_pendulum();
        break;
    }
}

void graph_effect_render(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    memset(frame, 0, sizeof(ws2815_pixel_t) * GRAPH_RINGS * GRAPH_PIXELS);
    switch (effect.kind) {
    case GRAPH_ECHO: render_echo(frame); break;
    case GRAPH_FACES_EFFECT: render_face(frame); break;
    case GRAPH_POLES: render_poles(frame); break;
    case GRAPH_BREATH: render_breath(frame); break;
    case GRAPH_SPARKS: render_sparks(frame); break;
    case GRAPH_WEAVE: render_weave(frame); break;
    case GRAPH_ECLIPSE: render_eclipse(frame); break;
    case GRAPH_CONSTELLATIONS: render_constellations(frame); break;
    case GRAPH_COMPASS: render_compass(frame); break;
    case GRAPH_IMPRINT: render_imprint(frame); break;
    case GRAPH_PENDULUM: render_pendulum(frame); break;
    }
}
