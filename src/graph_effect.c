#include "graph_effect.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "effect_tuning.h"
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

enum {
    ECHO_COUNT = 3, SPARK_COUNT = 16, SPARK_PATH_HISTORY = 3,
    REVERSE = 0x80, NO_DISTANCE = 1000, SOUND_HISTORY = 64,
};

typedef struct {
    unsigned surface, origin, exits;
    unsigned distance[NODE_COUNT];
    float age, brightness;
} echo_t;

typedef struct {
    uint8_t count, path[SPARK_PATH_HISTORY], visited;
    bool arrived;
    float distance, strength;
} spark_t;

_Static_assert(NODE_COUNT <= 8, "Spark routes store visited junctions in one byte");

static struct {
    graph_effect_kind_t kind;
    uint32_t random;
    unsigned frame, face, next_echo, next_spark;
    float sound, accent, fill, inside, phase, spawn;
    echo_t echoes[ECHO_COUNT];
    spark_t sparks[SPARK_COUNT];
    uint8_t bands[AUDIO_BANDS];
    uint8_t trace[GRAPH_RINGS][GRAPH_PIXELS];
    float links[SURFACE_COUNT][ARC_COUNT];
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

static bool every(unsigned interval)
{
    return interval != 0 && effect.frame % interval == 0;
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
    return echo->brightness * glow(echo->age - distance, TUNING(ECHO_WAVE_WIDTH)) /
           (1.0f + distance * TUNING(ECHO_DISTANCE_LOSS));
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
                const float white = 1.0f / (1.0f + distance * TUNING(ECHO_COLOR_SHIFT));
                light(frame, arc_pixel(arc, k), TUNING(ECHO_WHITE_RED) * level * white,
                      (16.0f + TUNING(ECHO_WHITE_GREEN) * white) * level, TUNING(ECHO_BLUE_PEAK) * level);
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
        const float fade = clamp((TUNING(FACES_CYCLE_LENGTH) - effect.fill) * TUNING(FACES_FADE_RATE));
        for (unsigned a = 0; a < 3; ++a) {
            const graph_arc_t *arc = &GRAPH_ARCS[surface][face[a]];
            for (unsigned k = 0; k < arc_length(arc); ++k, ++offset) {
                const float lit = clamp((head - offset) * TUNING(FACES_EDGE_TRANSITION));
                const float edge = glow(head - offset, TUNING(FACES_HEAD_WIDTH));
                const float value = opacity * fade * lit * (1.0f - TUNING(FACES_EDGE_GAIN) * (1.0f - edge));
                light(frame, arc_pixel(arc, k), color[0] * value, color[1] * value, color[2] * value);
            }
        }
    }
}

static void render_poles(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    const float meeting = TUNING(POLES_MEET_HEIGHT) + TUNING(POLES_SOUND_MEET_SHIFT) * effect.fill;
    const float idle = TUNING(POLES_IDLE_GLOW);
    const float brightness = idle + (1.0f - idle) * clamp(effect.fill + 0.24f * effect.accent);
    const float progress = fminf(1.0f, effect.phase / 0.69f);
    const float top = 1.12f + (meeting - 1.12f) * progress;
    const float bottom = -1.12f + (meeting + 1.12f) * progress;
    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        for (unsigned pixel = 0; pixel < GRAPH_PIXELS; ++pixel) {
            const graph_pixel_t p = {ring, pixel};
            const float height = RING_HEIGHTS[ring][pixel] / (float)OUTER_RADIUS;
            if (effect.phase < 0.77f) {
                const float width = TUNING(POLES_BAND_WIDTH) + TUNING(POLES_SOUND_BAND_WIDTH) * effect.fill;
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
                    const float wave = glow(spread - age * 0.62f, TUNING(POLES_WAVE_WIDTH)) * (1.0f - age) * brightness;
                    light(frame, p, 102.0f * wave, 64.0f * wave, 132.0f * wave);
                }
                if (effect.accent > 0.03f) {
                    const float flash = glow(spread - effect.travel, TUNING(POLES_FLASH_WIDTH)) * effect.accent * TUNING(POLES_FLASH_GAIN);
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
    const float quiet = 1.0f - TUNING(BREATH_VOICE_DIP) * effect.fill;
    for (unsigned surface = 0; surface < SURFACE_COUNT; ++surface) {
        bool drawn[GRAPH_RINGS][GRAPH_PIXELS] = {0};
        const bool outer = surface == SURFACE_OUTER;
        const float body = outer ? effect.fill : 1.0f - effect.fill;
        const float outline = outer ? TUNING(BREATH_OUTSIDE_GLOW) : 0.0f;
        const float inner_outline = outer ? 0.0f : TUNING(BREATH_INSIDE_GLOW);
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
                const float crest = glow(azimuth + TUNING(BREATH_CREST_TILT) * point.z - TUNING(BREATH_CREST_HEIGHT),
                                         TUNING(BREATH_CREST_WIDTH)) * quiet;
                const float height = RING_HEIGHTS[p.ring][p.pixel] / (float)OUTER_RADIUS;
                const float ripple = glow(height + 1.0f - effect.phase, TUNING(BREATH_RIPPLE_WIDTH)) * effect.accent *
                                     TUNING(BREATH_RIPPLE_GAIN);
                const float level = density * (0.42f + 0.14f * height) * TUNING(BREATH_BODY_GAIN);
                const float warm = outer ? 1.0f : 0.25f;
                light(frame, p, 3.0f * outline + 9.0f * level * warm + 11.0f * ripple + 1.8f * crest * outline,
                      outline + inner_outline + 8.0f * level + 14.0f * ripple + 1.1f * crest,
                      outline + 2.0f * inner_outline + 15.0f * level + 21.0f * ripple +
                      (0.5f * outline + 2.0f * inner_outline) * crest);
            }
        }
    }
}

static uint8_t next_spark_route(unsigned node, uint8_t incoming, uint8_t visited)
{
    const graph_arc_t *arcs = GRAPH_ARCS[SURFACE_OUTER];
    const unsigned ring = incoming == UINT8_MAX ? UINT8_MAX : arcs[incoming & ~REVERSE].ring;
    uint8_t candidates[2][ARC_COUNT];
    unsigned counts[2] = {0};
    for (unsigned a = 0; a < ARC_COUNT; ++a) {
        const graph_arc_t *arc = &arcs[a];
        if (arc->start != node && arc->end != node) {
            continue;
        }
        const unsigned destination = arc->start == node ? arc->end : arc->start;
        // Every equatorial junction has an exit to the top. Visiting each junction once prevents loops.
        if (visited & (1u << destination)) {
            continue;
        }
        const bool turns = arc->ring != ring;
        candidates[turns][counts[turns]++] = arc->start == node ? a : a | REVERSE;
    }
    bool turn = random_value() % 65536 < 65536.0f * TUNING(SPARKS_SWITCH_CHANCE);
    if (counts[turn] == 0) {
        turn = !turn;
    }
    return counts[turn] ? candidates[turn][random_value() % counts[turn]] : UINT8_MAX;
}

static void start_spark(float strength)
{
    const uint8_t visited = 1u << NODE_BOTTOM;
    for (unsigned i = 0; i < SPARK_COUNT; ++i) {
        const unsigned slot = (effect.next_spark + i) % SPARK_COUNT;
        if (effect.sparks[slot].count == 0) {
            const uint8_t route = next_spark_route(NODE_BOTTOM, UINT8_MAX, visited);
            if (route != UINT8_MAX) {
                effect.sparks[slot] = (spark_t){.count = 1, .path = {route}, .visited = visited, .strength = strength};
                effect.next_spark = (slot + 1) % SPARK_COUNT;
            }
            return;
        }
    }
}

static unsigned spark_arc_length(uint8_t route)
{
    // Use the same distance between nodes on both surfaces.
    return arc_length(&GRAPH_ARCS[SURFACE_OUTER][route & ~REVERSE]) + 1;
}

static float spark_reach(void)
{
    return fmaxf(TUNING(SPARKS_TRAIL_LENGTH), TUNING(SPARKS_HEAD_WIDTH));
}

static void tick_sparks(uint8_t sound)
{
    for (unsigned i = 0; i < SPARK_COUNT; ++i) {
        spark_t *spark = &effect.sparks[i];
        if (!spark->count) {
            continue;
        }
        spark->distance += TUNING(SPARKS_BASE_SPEED) + TUNING(SPARKS_SOUND_SPEED_GAIN) * spark->strength;
        if (spark->arrived) {
            if (spark->distance >= spark_arc_length(spark->path[0]) + spark_reach()) {
                spark->count = 0;
            }
            continue;
        }
        while (spark->distance >= spark_arc_length(spark->path[0])) {
            const uint8_t previous = spark->path[0];
            const graph_arc_t *arc = &GRAPH_ARCS[SURFACE_OUTER][previous & ~REVERSE];
            const unsigned node = previous & REVERSE ? arc->start : arc->end;
            if (node == NODE_TOP) {
                // Render the peak even when this step would have overshot it.
                spark->distance = spark_arc_length(previous);
                spark->arrived = true;
                break;
            }
            spark->visited |= 1u << node;
            const uint8_t next = next_spark_route(node, previous, spark->visited);
            if (next == UINT8_MAX) {
                spark->count = 0;
                break;
            }
            spark->distance -= spark_arc_length(previous);
            memmove(spark->path + 1, spark->path, sizeof(spark->path) - 1);
            spark->path[0] = next;
            if (spark->count < SPARK_PATH_HISTORY) {
                ++spark->count;
            }
        }
    }

    const float threshold = TUNING(SPARKS_SOUND_THRESHOLD);
    const float level = clamp((sound / 255.0f - threshold) / (1.0f - threshold));
    if (level == 0.0f) {
        effect.spawn = 0.0f;
    } else {
        effect.spawn += TUNING(SPARKS_SOUND_SPAWN) * level;
        if (effect.spawn >= 1.0f) {
            effect.spawn -= 1.0f;
            start_spark(sound / 255.0f);
        }
    }
}

static uint8_t spark_profile(float behind)
{
    const float head = clamp(1.0f - fabsf(behind) / TUNING(SPARKS_HEAD_WIDTH));
    const float trail = behind < 0.0f ? 0.0f : 0.68f * clamp(1.0f - behind / TUNING(SPARKS_TRAIL_LENGTH));
    return (uint8_t)(255.0f * fmaxf(head, trail));
}

static void mark_spark(uint8_t mask[GRAPH_RINGS][GRAPH_PIXELS], graph_pixel_t pixel, uint8_t level)
{
    if (pixel.ring != UINT8_MAX && level > mask[pixel.ring][pixel.pixel]) {
        mask[pixel.ring][pixel.pixel] = level;
    }
}

static void render_spark_arc(uint8_t mask[GRAPH_RINGS][GRAPH_PIXELS], uint8_t route, float distance)
{
    const unsigned arc_index = route & ~REVERSE;
    const unsigned span = spark_arc_length(route);
    const bool reverse = route & REVERSE;
    for (unsigned surface = 0; surface < SURFACE_COUNT; ++surface) {
        const graph_arc_t *arc = &GRAPH_ARCS[surface][arc_index];
        const unsigned start = reverse ? arc->end : arc->start;
        const unsigned end = reverse ? arc->start : arc->end;
        mark_spark(mask, GRAPH_CENTERS[surface][start], spark_profile(distance));
        mark_spark(mask, GRAPH_CENTERS[surface][end], spark_profile(distance - span));
        const unsigned last = arc_length(arc) - 1;
        for (unsigned k = 0; k <= last; ++k) {
            const float offset = 1.0f + (float)k * (span - 2) / last;
            mark_spark(mask, arc_pixel(arc, reverse ? last - k : k), spark_profile(distance - offset));
        }
    }
}

static void render_sparks(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    uint8_t mask[GRAPH_RINGS][GRAPH_PIXELS];
    for (unsigned i = 0; i < SPARK_COUNT; ++i) {
        const spark_t *spark = &effect.sparks[i];
        if (!spark->count) {
            continue;
        }
        // A physical pixel shared by the surfaces receives this spark only once.
        memset(mask, 0, sizeof(mask));
        float distance = spark->distance;
        for (unsigned a = 0; a < spark->count; ++a) {
            const uint8_t route = spark->path[a];
            if (a > 0) {
                const unsigned span = spark_arc_length(route);
                if (distance >= spark_reach()) {
                    break;
                }
                distance += span;
            }
            render_spark_arc(mask, route, distance);
        }
        const float brightness = TUNING(SPARKS_SPARK_GLOW) *
            (TUNING(SPARKS_BASE_GLOW) + TUNING(SPARKS_SOUND_GLOW) * spark->strength);
        for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
            for (unsigned pixel = 0; pixel < GRAPH_PIXELS; ++pixel) {
                if (mask[ring][pixel]) {
                    const float level = mask[ring][pixel] / 255.0f;
                    const float glow = brightness * level;
                    light(frame, (graph_pixel_t){ring, pixel}, 147.0f * glow,
                          94.0f * glow * level, 22.0f * glow * level);
                }
            }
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
            effect.trace[ring][pixel] = effect.trace[ring][pixel] * (unsigned)TUNING(WEAVE_TRAIL_HOLD) / 256U;
        }
    }
    const unsigned steps = effect.sound > TUNING(WEAVE_SOUND_THRESHOLD) ?
                           TUNING(WEAVE_SOUND_STEPS) : TUNING(WEAVE_IDLE_STEPS);
    for (unsigned i = 0; i < steps; ++i) {
        uint8_t route = effect.route[0];
        if (effect.travel >= arc_length(route_arc(route))) {
            const bool cross = effect.turn_at_node || random_value() % 65536 < 65536.0f * TUNING(WEAVE_CROSS_CHANCE);
            route = next_thread(route, cross);
            effect.route[0] = route;
            effect.travel = 0.0f;
            effect.turn_at_node = false;
        }
        const graph_pixel_t p = route_pixel(route, (unsigned)effect.travel);
        effect.trace[p.ring][p.pixel] = 255 - (steps - 1 - i) * (unsigned)TUNING(WEAVE_STEP_FADE);
        effect.travel += 1.0f;
    }
}

static void render_weave(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    static const uint8_t colors[][3] = {{14, 83, 131}, {121, 29, 95}, {19, 120, 73}};
    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        for (unsigned i = 0; i < GRAPH_PIXELS; ++i) {
            const float value = effect.trace[ring][i] / 255.0f;
            const float shine = clamp((value - TUNING(WEAVE_HEAD_THRESHOLD)) * 3.8f) * TUNING(WEAVE_HEAD_GLOW);
            light(frame, (graph_pixel_t){ring, i}, colors[ring][0] * value + shine,
                  colors[ring][1] * value + shine, colors[ring][2] * value + shine);
        }
    }
}

static void render_eclipse(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    const float dx = 0.85f * cosf(effect.phase);
    const float dy = 0.85f * sinf(effect.phase);
    const float edge = TUNING(ECLIPSE_SHADOW_EDGE) - TUNING(ECLIPSE_SOUND_SHADOW) * effect.fill;
    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        const spatial_point_t *points = spatial_ring_points(ring);
        for (unsigned i = 0; i < GRAPH_PIXELS; ++i) {
            const float distance = dx * points[i].x + dy * points[i].y + TUNING(ECLIPSE_TILT) * points[i].z - edge;
            const float corona = glow(distance, TUNING(ECLIPSE_CORONA_WIDTH)) * TUNING(ECLIPSE_CORONA_GLOW);
            const float sun = clamp(distance * 2.0f) * TUNING(ECLIPSE_DISC_GLOW);
            const float white = effect.accent * corona * TUNING(ECLIPSE_FLASH_GLOW);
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
        float *life = &effect.links[edge / ARC_COUNT][edge % ARC_COUNT];
        if (*life == 0) {
            *life = 1.0f;
            return;
        }
    }
    effect.links[start / ARC_COUNT][start % ARC_COUNT] = 1.0f;
}

static void render_constellations(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    for (unsigned surface = 0; surface < SURFACE_COUNT; ++surface) {
        for (unsigned i = 0; i < ARC_COUNT; ++i) {
            const graph_arc_t *arc = &GRAPH_ARCS[surface][i];
            const unsigned length = arc_length(arc);
            const float phase = TUNING(STARS_TWINKLE_SPEED) * effect.frame + 2.7f * i + surface;
            const float floor = TUNING(STARS_STAR_FLOOR);
            const float star = floor + (1.0f - floor) * (0.5f + 0.5f * sinf(phase));
            const float center = star * TUNING(STARS_STAR_GLOW);
            const float node = star * TUNING(STARS_NODE_GLOW);
            const unsigned middle = 4 + (i * 11 + surface * 7) % (length - 8);
            light(frame, arc_pixel(arc, middle), 27.0f * center, 31.0f * center, 54.0f * center);
            light(frame, arc_pixel(arc, 0), 11.0f * node, 15.0f * node, 22.0f * node);
            const float life = effect.links[surface][i];
            if (life == 0) {
                continue;
            }
            const float length_fraction = clamp((1.0f - life) * TUNING(STARS_LIFE_TICKS) / TUNING(STARS_BUILD_TICKS));
            const float fade = clamp(life * TUNING(STARS_LIFE_TICKS) / TUNING(STARS_FADE_TICKS)) * TUNING(STARS_LINE_GLOW);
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
            const float sweep = 1.0f - TUNING(COMPASS_SWEEP_DEPTH) *
                                        (1.0f - points[i].x * dx - points[i].y * dy);
            for (unsigned band = 0; band < AUDIO_BANDS; ++band) {
                const float level = clamp(effect.bands[band] / 255.0f * effect_tuning_frame[TUNE_COMPASS_BASS_GAIN + band]);
                const float center = (band - 1.0f) * TUNING(COMPASS_BAND_SPACING);
                const float palette = glow(height - center, TUNING(COMPASS_BAND_WIDTH) + TUNING(COMPASS_SOUND_WIDTH) * level);
                const float amount = palette * (TUNING(COMPASS_IDLE_GLOW) + TUNING(COMPASS_SOUND_GLOW) * level) * sweep;
                light(frame, p, BAND_COLORS[band][0] * amount, BAND_COLORS[band][1] * amount,
                      BAND_COLORS[band][2] * amount);
            }
        }
    }
}

static void render_imprint(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    const unsigned history_ticks = TUNING(IMPRINT_HISTORY_TICKS);
    float fade[SOUND_HISTORY];
    for (unsigned age = 0; age < history_ticks; ++age) {
        fade[age] = powf(1.0f - age / (float)history_ticks, TUNING(IMPRINT_FADE_POWER));
    }
    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        for (unsigned i = 0; i < GRAPH_PIXELS; ++i) {
            const unsigned angle = (uint16_t)(RING_ANGLES[ring][i] + ring * (unsigned)TUNING(IMPRINT_RING_OFFSET));
            const unsigned age = angle * history_ticks / 65536;
            const unsigned slot = (effect.write_head + SOUND_HISTORY - 1 - age) % SOUND_HISTORY;
            const float amount = (effect.history[slot] / 255.0f) * fade[age];
            const uint8_t *color = BAND_COLORS[effect.history_color[slot]];
            const float head = ((effect.frame + age) % history_ticks < (unsigned)TUNING(IMPRINT_HEAD_LENGTH)) ?
                               TUNING(IMPRINT_HEAD_GLOW) : 0.0f;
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
    const float next = effect.phase + TUNING(PENDULUM_IDLE_STEP) + TUNING(PENDULUM_SOUND_STEP) * effect.sound;
    if (effect.turn_at_node &&
        ((effect.phase < 1.571f && next >= 1.571f) || (effect.phase < 4.712f && next >= 4.712f))) {
        const unsigned side = next < 3.142f ? 0 : 1;
        pendulum_routes(route_end(effect.route[side]));
        effect.turn_at_node = false;
        effect.phase = 0.0f;
        effect.fill = TUNING(PENDULUM_SWITCH_RANGE);
        return;
    }
    effect.phase = next >= 6.2831853f ? next - 6.2831853f : next;
    const float idle = TUNING(PENDULUM_IDLE_RANGE);
    effect.fill = effect.turn_at_node ? 1.0f : idle + (effect.fill - idle) * TUNING(PENDULUM_RANGE_HOLD);
}

static void render_pendulum(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    const float travel = sinf(effect.phase) * effect.fill;
    const float direction = cosf(effect.phase);
    const float tail = TUNING(PENDULUM_TRAIL_OFFSET) * direction;
    for (unsigned side = 0; side < 2; ++side) {
        const uint8_t route = effect.route[side];
        const unsigned length = arc_length(route_arc(route));
        for (unsigned i = 0; i < length; ++i) {
            const float p = (side == 0 ? 1.0f : -1.0f) * i / (length - 1);
            const float core = glow(p - travel, TUNING(PENDULUM_CORE_WIDTH));
            const float trace = glow(p - travel + tail, TUNING(PENDULUM_TRAIL_WIDTH)) * (1.0f - core) * TUNING(PENDULUM_TRAIL_GLOW);
            light(frame, route_pixel(route, i), 116.0f * core * TUNING(PENDULUM_CORE_GLOW) + 20.0f * trace,
                  143.0f * core * TUNING(PENDULUM_CORE_GLOW) + 75.0f * trace,
                  155.0f * core * TUNING(PENDULUM_CORE_GLOW) + 99.0f * trace);
        }
    }
}

void graph_effect_reset(graph_effect_kind_t kind, uint32_t seed)
{
    memset(&effect, 0, sizeof(effect));
    effect.kind = kind;
    effect.random = seed ? seed : 1;
    if (kind == GRAPH_ECHO) {
        start_echo(TUNING(ECHO_START_STRENGTH));
    } else if (kind == GRAPH_WEAVE) {
        effect.route_surface = random_value() % SURFACE_COUNT;
        effect.route[0] = random_value() % ARC_COUNT;
    } else if (kind == GRAPH_CONSTELLATIONS) {
        add_constellation();
    } else if (kind == GRAPH_PENDULUM) {
        effect.route_surface = random_value() % SURFACE_COUNT;
        effect.fill = TUNING(PENDULUM_IDLE_RANGE);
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
        effect.inside = fmaxf(effect.inside, TUNING(FACES_CLAP_INSIDE));
        break;
    case GRAPH_BREATH:
        effect.phase = 0.0f;
        break;
    case GRAPH_SPARKS:
        start_spark(clamp(strength / 64.0f));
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
        effect.fill = clamp(effect.fill + TUNING(PENDULUM_CLAP_RANGE) * effect.accent);
        if (TUNING(PENDULUM_CLAPS_TO_SWITCH) >= 1 && ++effect.route_claps >= (unsigned)TUNING(PENDULUM_CLAPS_TO_SWITCH)) {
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
            effect.echoes[i].age += TUNING(ECHO_TRAVEL_SPEED) + TUNING(ECHO_SOUND_TRAVEL) * effect.sound;
            if (effect.echoes[i].age > TUNING(ECHO_LIFETIME)) {
                effect.echoes[i].brightness = 0.0f;
            }
        }
        if (every(TUNING(ECHO_IDLE_INTERVAL))) {
            start_echo(TUNING(ECHO_IDLE_STRENGTH));
        }
        break;
    case GRAPH_FACES_EFFECT:
        effect.fill += TUNING(FACES_FILL_STEP) + TUNING(FACES_SOUND_STEP) * effect.sound;
        effect.inside += (clamp(effect.accent * TUNING(FACES_INSIDE_GAIN)) - effect.inside) * TUNING(FACES_INSIDE_RESPONSE);
        if (effect.fill >= TUNING(FACES_CYCLE_LENGTH)) {
            effect.face = (effect.face + 1) % FACE_COUNT;
            effect.fill = 0.0f;
        }
        break;
    case GRAPH_POLES: {
        const float gate = TUNING(POLES_SOUND_GATE);
        const float level = clamp((effect.sound - gate) / (1.0f - gate));
        const float target = sqrtf(level);
        effect.fill += (target - effect.fill) * (target > effect.fill ? TUNING(POLES_FILL_ATTACK) : TUNING(POLES_FILL_RELEASE));
        effect.phase += TUNING(POLES_MOVE_SPEED) + TUNING(POLES_SOUND_MOTION) * effect.fill +
                        TUNING(POLES_ACCENT_SPEED) * effect.accent;
        effect.travel += TUNING(POLES_FLASH_SPEED);
        if (effect.phase >= 1.0f) {
            effect.phase -= 1.0f;
        }
        break;
    }
    case GRAPH_BREATH:
        effect.fill += (effect.sound - effect.fill) * (effect.sound > effect.fill ? TUNING(BREATH_VOICE_ATTACK) : TUNING(BREATH_VOICE_RELEASE));
        effect.phase += TUNING(BREATH_RIPPLE_SPEED);
        effect.travel += TUNING(BREATH_CREST_SPEED);
        if (effect.travel >= 6.2831853f) {
            effect.travel -= 6.2831853f;
        }
        break;
    case GRAPH_SPARKS:
        tick_sparks(sound);
        break;
    case GRAPH_WEAVE:
        tick_weave();
        break;
    case GRAPH_ECLIPSE:
        effect.fill += (effect.sound - effect.fill) * TUNING(ECLIPSE_RESPONSE);
        effect.phase += TUNING(ECLIPSE_ROTATION_STEP) + TUNING(ECLIPSE_SOUND_ROTATION) * effect.sound;
        if (effect.phase >= 6.2831853f) {
            effect.phase -= 6.2831853f;
        }
        break;
    case GRAPH_CONSTELLATIONS:
        for (unsigned surface = 0; surface < SURFACE_COUNT; ++surface) {
            for (unsigned i = 0; i < ARC_COUNT; ++i) {
                if (effect.links[surface][i] != 0) {
                    effect.links[surface][i] = fmaxf(0.0f, effect.links[surface][i] - 1.0f / TUNING(STARS_LIFE_TICKS));
                }
            }
        }
        if (every(TUNING(STARS_IDLE_INTERVAL))) {
            add_constellation();
        }
        break;
    case GRAPH_COMPASS:
        memcpy(effect.bands, bands, sizeof(effect.bands));
        effect.phase += TUNING(COMPASS_SWEEP_STEP);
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
            (uint8_t)fminf(255.0f, fmaxf(effect.pending_impact * 255.0f * TUNING(IMPRINT_ACCENT_GAIN),
                                         sound * TUNING(IMPRINT_AUDIO_GAIN)));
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
