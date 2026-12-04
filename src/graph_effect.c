#include "graph_effect.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "effect_tuning.h"
#include "esp_timer.h"
#include "orbit_effect.h"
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
    ECHO_COUNT = 3, SPARK_COUNT = 16, SPARK_PATH_HISTORY = 3, ASTEROID_COUNT = 5,
    WEAVE_THREADS = 3, WEAVE_HUES = 72, PLANE_SHOTS = 12,
    REVERSE = 0x80, NO_DISTANCE = 1000, SOUND_HISTORY = 64, HORIZONTAL_RING = 2,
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

typedef struct {
    uint8_t trace[GRAPH_RINGS][GRAPH_PIXELS];
    uint8_t surface, route, step, life_scale;
    bool turn_at_node, fading;
    unsigned age, fade_frames;
    float hue;
} weave_thread_t;

typedef struct {
    spatial_point_t axis, target;
    float azimuth, sound, impulse;
    bool beacon;
} spotlight_t;

typedef struct {
    uint8_t route[2];
    bool active;
    float distance, strength;
} asteroid_t;

typedef struct {
    float angle, velocity;
    unsigned last_bottom_frame;
    uint8_t route[2][2];
} pendulum_t;

typedef struct {
    float volume, rotation_volume, rotation, flash, impulse, clap_speed;
    unsigned flash_wait, clap_wait, forward_frames;
    bool forward, clap_forward;
} equator_t;

typedef struct {
    float phase, level;
} spectral_ring_t;

typedef struct {
    float progress;
    bool active;
} plane_shot_t;

enum { COUNTER_WAVE_PAIRS = 5 };

typedef struct {
    float progress, strength;
    uint16_t origin;
} counter_wave_t;

typedef struct {
    ws2815_pixel_t color;
    uint8_t level;
} ink_pixel_t;

typedef struct {
    float level, age;
    uint16_t origin;
    bool spill_armed;
} overflow_t;

enum { SHADOW_PULSES = 3, SPIRAL_COUNT = 2, SPIRAL_LEGS = 3 };

typedef struct {
    spatial_point_t axis;
    float age, strength;
} shadow_pulse_t;

_Static_assert(NODE_COUNT <= 8, "Spark routes store visited junctions in one byte");
_Static_assert((int)GRAPH_RINGS == (int)AUDIO_BANDS, "Each spectral ring needs one frequency band");

static struct {
    graph_effect_kind_t kind;
    uint32_t random;
    unsigned frame, face, next_echo, next_spark;
    float sound, accent, fill, inside, phase, spawn;
    echo_t echoes[ECHO_COUNT];
    echo_t lightning[2][SURFACE_COUNT];
    unsigned next_lightning;
    spark_t sparks[SPARK_COUNT];
    uint8_t bands[AUDIO_BANDS];
    weave_thread_t threads[WEAVE_THREADS];
    spotlight_t spotlight;
    asteroid_t asteroids[ASTEROID_COUNT];
    float links[SURFACE_COUNT][ARC_COUNT];
    uint8_t star_offsets[SURFACE_COUNT][ARC_COUNT];
    int64_t stars_started_at;
    uint8_t history[SOUND_HISTORY];
    uint8_t history_color[SOUND_HISTORY];
    unsigned write_head;
    pendulum_t pendulum;
    equator_t equator;
    spectral_ring_t spectral_rings[GRAPH_RINGS];
    plane_shot_t plane_shots[PLANE_SHOTS];
    unsigned next_plane_shot;
    counter_wave_t counter_waves[COUNTER_WAVE_PAIRS];
    unsigned next_counter_wave;
    uint8_t pencil_route;
    unsigned pencil_step;
    overflow_t overflow;
    shadow_pulse_t shadows[SHADOW_PULSES];
    unsigned next_shadow;
    uint8_t spiral_routes[SPIRAL_COUNT][SPIRAL_LEGS];
    int8_t fork_shape[GRAPH_RINGS][GRAPH_PIXELS];
    ink_pixel_t ink[GRAPH_RINGS][GRAPH_PIXELS];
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

uint16_t graph_ring_angle(unsigned ring, unsigned pixel)
{
    const uint16_t angle = CALIBRATED_ANGLES[ring][pixel];
    return angle == UINT16_MAX ? RING_ANGLES[ring][pixel] : angle;
}

uint16_t graph_horizontal_sweep_angle(unsigned pixel)
{
    // The shared cyan junction is opposite the zero of the spatial axes.
    return (uint16_t)(graph_ring_angle(HORIZONTAL_RING, pixel) - 32768);
}

unsigned graph_horizontal_shared_pixel(void)
{
    return GRAPH_CENTERS[SURFACE_OUTER][NODE_CYAN].pixel;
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

static float glow_with_inverse_width(float distance, float inverse_width)
{
    const float level = 1.0f - fabsf(distance) * inverse_width;
    return level > 0.0f ? level * (2.0f - level) : 0.0f;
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

static void init_echo(echo_t *echo, unsigned surface, unsigned origin, float strength)
{
    *echo = (echo_t){.surface = surface, .origin = origin, .brightness = strength};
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

static void start_echo(float strength)
{
    const unsigned surface = random_value() % SURFACE_COUNT;
    const unsigned origin = random_value() % NODE_COUNT;
    init_echo(&effect.echoes[effect.next_echo], surface, origin, strength);
    effect.next_echo = (effect.next_echo + 1) % ECHO_COUNT;
}

static void start_lightning(float strength)
{
    const unsigned origin = random_value() % NODE_COUNT;
    echo_t *strike = effect.lightning[effect.next_lightning];
    init_echo(&strike[SURFACE_INNER], SURFACE_INNER, origin, strength);
    init_echo(&strike[SURFACE_OUTER], SURFACE_OUTER, origin, strength * 0.75f);
    strike[SURFACE_OUTER].age = -TUNING(LIGHTNING_OUTER_DELAY) * TUNING(LIGHTNING_SPEED);
    effect.next_lightning = (effect.next_lightning + 1) % 2;
}

static void render_echo_wave(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS], const echo_t *echo,
                             float width, float loss, float shift, float red, float green,
                             float green_floor, float blue)
{
    if (echo->brightness == 0.0f || echo->age < 0.0f) {
        return;
    }
    const graph_arc_t *arcs = GRAPH_ARCS[echo->surface];
    for (unsigned a = 0; a < ARC_COUNT; ++a) {
        const graph_arc_t *arc = &arcs[a];
        const bool initial = echo->exits & (1U << a);
        const unsigned start = !initial && arc->start == echo->origin ? NO_DISTANCE : echo->distance[arc->start];
        const unsigned end = !initial && arc->end == echo->origin ? NO_DISTANCE : echo->distance[arc->end];
        const unsigned length = arc_length(arc);
        for (unsigned k = 0; k < length; ++k) {
            const unsigned forward = start + k + 1;
            const unsigned backward = end + length - k;
            const unsigned distance = forward < backward ? forward : backward;
            const float level = echo->brightness * glow(echo->age - distance, width) / (1.0f + distance * loss);
            const float white = 1.0f / (1.0f + distance * shift);
            light(frame, arc_pixel(arc, k), red * level * white, (green_floor + green * white) * level, blue * level);
        }
    }
}

static void render_echo(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    for (unsigned i = 0; i < ECHO_COUNT; ++i) {
        render_echo_wave(frame, &effect.echoes[i], TUNING(ECHO_WAVE_WIDTH), TUNING(ECHO_DISTANCE_LOSS),
                         TUNING(ECHO_COLOR_SHIFT), TUNING(ECHO_WHITE_RED), TUNING(ECHO_WHITE_GREEN),
                         16.0f, TUNING(ECHO_BLUE_PEAK));
    }
}

static void tick_lightning(void)
{
    for (unsigned i = 0; i < 2; ++i) {
        for (unsigned surface = 0; surface < SURFACE_COUNT; ++surface) {
            echo_t *wave = &effect.lightning[i][surface];
            if (wave->brightness > 0.0f) {
                wave->age += TUNING(LIGHTNING_SPEED);
                if (wave->age > 164.0f + TUNING(LIGHTNING_WIDTH)) {
                    wave->brightness = 0.0f;
                }
            }
        }
    }
    if (every(TUNING(LIGHTNING_IDLE_INTERVAL))) {
        start_lightning(TUNING(LIGHTNING_IDLE_STRENGTH));
    }
}

static void render_lightning(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    for (unsigned i = 0; i < 2; ++i) {
        const float width = TUNING(LIGHTNING_WIDTH);
        const float loss = TUNING(LIGHTNING_DISTANCE_LOSS);
        render_echo_wave(frame, &effect.lightning[i][SURFACE_INNER], width, loss, 0.006f,
                         250.0f, 230.0f, 12.0f, 255.0f);
        render_echo_wave(frame, &effect.lightning[i][SURFACE_OUTER], width, loss, 0.0f,
                         43.0f, 112.0f, 0.0f, 255.0f);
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
    const bool show_bands = effect.phase < 0.77f;
    const bool show_wave = effect.phase >= 0.69f;
    const bool show_flash = effect.accent > 0.03f;
    const float band_width = 1.0f / (TUNING(POLES_BAND_WIDTH) + TUNING(POLES_SOUND_BAND_WIDTH) * effect.fill);
    const float fade = brightness * clamp((0.77f - effect.phase) / 0.10f);
    const float age = (effect.phase - 0.69f) / 0.31f;
    const float wave_width = 1.0f / TUNING(POLES_WAVE_WIDTH);
    const float flash_width = 1.0f / TUNING(POLES_FLASH_WIDTH);
    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        for (unsigned pixel = 0; pixel < GRAPH_PIXELS; ++pixel) {
            const graph_pixel_t p = {ring, pixel};
            if (show_bands) {
                const float height = RING_HEIGHTS[ring][pixel] * (1.0f / OUTER_RADIUS);
                const float cyan = glow_with_inverse_width(height - top, band_width) * fade;
                const float amber = glow_with_inverse_width(height - bottom, band_width) * fade;
                if (cyan > 0.0f || amber > 0.0f) {
                    light(frame, p, 6.0f * cyan + 115.0f * amber,
                          88.0f * cyan + 51.0f * amber, 132.0f * cyan + 5.0f * amber);
                }
            }
            if (ring == HORIZONTAL_RING && (show_wave || show_flash)) {
                const unsigned azimuth = graph_ring_angle(ring, pixel) & 0x7fff;
                const float spread = (azimuth <= 16384 ? azimuth : 32768 - azimuth) * (1.0f / 32768.0f);
                if (show_wave) {
                    const float wave = glow_with_inverse_width(spread - age * 0.62f, wave_width) *
                                       (1.0f - age) * brightness;
                    if (wave != 0.0f) {
                        light(frame, p, 102.0f * wave, 64.0f * wave, 132.0f * wave);
                    }
                }
                if (show_flash) {
                    const float flash = glow_with_inverse_width(spread - effect.travel, flash_width) *
                                        effect.accent * TUNING(POLES_FLASH_GAIN);
                    if (flash > 0.0f) {
                        light(frame, p, 148.0f * flash, 124.0f * flash, 158.0f * flash);
                    }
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
    const float crest_tilt = TUNING(BREATH_CREST_TILT);
    const float crest_height = TUNING(BREATH_CREST_HEIGHT);
    const float crest_width = 1.0f / TUNING(BREATH_CREST_WIDTH);
    const float ripple_width = 1.0f / TUNING(BREATH_RIPPLE_WIDTH);
    const float ripple_gain = TUNING(BREATH_RIPPLE_GAIN) * effect.accent;
    for (unsigned surface = 0; surface < SURFACE_COUNT; ++surface) {
        bool drawn[GRAPH_RINGS][GRAPH_PIXELS] = {0};
        const bool outer = surface == SURFACE_OUTER;
        const float body = outer ? effect.fill : 1.0f - effect.fill;
        const float outline = outer ? TUNING(BREATH_OUTSIDE_GLOW) : 0.0f;
        const float inner_outline = outer ? 0.0f : TUNING(BREATH_INSIDE_GLOW);
        const float density = body * (outer ? 0.25f + 0.75f * body : body);
        const float body_gain = density * TUNING(BREATH_BODY_GAIN);
        const float warm = outer ? 1.0f : 0.25f;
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
                const float crest = glow_with_inverse_width(azimuth + crest_tilt * point.z - crest_height,
                                                           crest_width) * quiet;
                const float height = RING_HEIGHTS[p.ring][p.pixel] * (1.0f / OUTER_RADIUS);
                const float ripple = ripple_gain > 0.0f ?
                    glow_with_inverse_width(height + 1.0f - effect.phase, ripple_width) * ripple_gain : 0.0f;
                const float level = (0.42f + 0.14f * height) * body_gain;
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

static unsigned route_span(uint8_t route)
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
            if (spark->distance >= route_span(spark->path[0]) + spark_reach()) {
                spark->count = 0;
            }
            continue;
        }
        while (spark->distance >= route_span(spark->path[0])) {
            const uint8_t previous = spark->path[0];
            const graph_arc_t *arc = &GRAPH_ARCS[SURFACE_OUTER][previous & ~REVERSE];
            const unsigned node = previous & REVERSE ? arc->start : arc->end;
            if (node == NODE_TOP) {
                // Render the peak even when this step would have overshot it.
                spark->distance = route_span(previous);
                spark->arrived = true;
                break;
            }
            spark->visited |= 1u << node;
            const uint8_t next = next_spark_route(node, previous, spark->visited);
            if (next == UINT8_MAX) {
                spark->count = 0;
                break;
            }
            spark->distance -= route_span(previous);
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
        const unsigned interval = TUNING(SPARKS_IDLE_INTERVAL);
        if (interval > 0 && (effect.frame == 1 || every(interval))) {
            start_spark(0.0f);
        }
    } else {
        effect.spawn += TUNING(SPARKS_SOUND_SPAWN) * level;
        if (effect.spawn >= 1.0f) {
            effect.spawn -= 1.0f;
            start_spark(sound / 255.0f);
        }
    }
}

static uint8_t route_light_profile(float behind, float head_width, float trail_length)
{
    const float head = clamp(1.0f - fabsf(behind) / head_width);
    const float trail = behind < 0.0f ? 0.0f : 0.68f * clamp(1.0f - behind / trail_length);
    return (uint8_t)(255.0f * fmaxf(head, trail));
}

static void mark_route_light(uint8_t mask[GRAPH_RINGS][GRAPH_PIXELS], graph_pixel_t pixel, uint8_t level)
{
    if (pixel.ring != UINT8_MAX && level > mask[pixel.ring][pixel.pixel]) {
        mask[pixel.ring][pixel.pixel] = level;
    }
}

static void render_route_light(uint8_t mask[GRAPH_RINGS][GRAPH_PIXELS], uint8_t route, float distance,
                               float head_width, float trail_length)
{
    const unsigned arc_index = route & ~REVERSE;
    const unsigned span = route_span(route);
    const bool reverse = route & REVERSE;
    for (unsigned surface = 0; surface < SURFACE_COUNT; ++surface) {
        const graph_arc_t *arc = &GRAPH_ARCS[surface][arc_index];
        const unsigned start = reverse ? arc->end : arc->start;
        const unsigned end = reverse ? arc->start : arc->end;
        mark_route_light(mask, GRAPH_CENTERS[surface][start], route_light_profile(distance, head_width, trail_length));
        mark_route_light(mask, GRAPH_CENTERS[surface][end], route_light_profile(distance - span, head_width, trail_length));
        const unsigned last = arc_length(arc) - 1;
        for (unsigned k = 0; k <= last; ++k) {
            const float offset = 1.0f + (float)k * (span - 2) / last;
            mark_route_light(mask, arc_pixel(arc, reverse ? last - k : k),
                             route_light_profile(distance - offset, head_width, trail_length));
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
                const unsigned span = route_span(route);
                if (distance >= spark_reach()) {
                    break;
                }
                distance += span;
            }
            render_route_light(mask, route, distance, TUNING(SPARKS_HEAD_WIDTH), TUNING(SPARKS_TRAIL_LENGTH));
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

static const graph_arc_t *route_arc(unsigned surface, uint8_t route)
{
    return &GRAPH_ARCS[surface][route & ~REVERSE];
}

static graph_pixel_t route_pixel(unsigned surface, uint8_t route, unsigned step)
{
    const graph_arc_t *arc = route_arc(surface, route);
    return arc_pixel(arc, route & REVERSE ? arc_length(arc) - 1 - step : step);
}

static unsigned route_end(unsigned surface, uint8_t route)
{
    const graph_arc_t *arc = route_arc(surface, route);
    return route & REVERSE ? arc->start : arc->end;
}

static unsigned outgoing_routes(unsigned surface, unsigned node, uint8_t routes[ARC_COUNT])
{
    const graph_arc_t *arcs = GRAPH_ARCS[surface];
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

static void weave_cross_junction(weave_thread_t *thread, bool switch_ring)
{
    const unsigned node = route_end(thread->surface, thread->route);
    const unsigned ring = route_arc(thread->surface, thread->route)->ring;
    thread->surface = (thread->surface + 1) % SURFACE_COUNT;

    uint8_t routes[ARC_COUNT];
    const unsigned count = outgoing_routes(thread->surface, node, routes);
    unsigned matching = 0;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t candidate = routes[i];
        if ((route_arc(thread->surface, candidate)->ring != ring) == switch_ring) {
            routes[matching++] = candidate;
        }
    }
    thread->route = routes[random_value() % (matching ? matching : count)];
    thread->step = 0;
    thread->turn_at_node = false;
}

static float weave_birth_hue(unsigned index)
{
    if (TUNING(WEAVE_RANDOM_COLORS) < 0.5f) {
        const float hues[WEAVE_THREADS] = {TUNING(WEAVE_HUE_1), TUNING(WEAVE_HUE_2), TUNING(WEAVE_HUE_3)};
        return hues[index];
    }

    // Keep new colors distinct from those of the other threads and this slot's previous color.
    const unsigned start = random_value() % WEAVE_HUES;
    for (unsigned offset = 0; offset < WEAVE_HUES; ++offset) {
        const float hue = (start + offset) % WEAVE_HUES * (360.0f / WEAVE_HUES);
        bool distinct = true;
        for (unsigned i = 0; i < WEAVE_THREADS; ++i) {
            const weave_thread_t *other = &effect.threads[i];
            const float difference = fabsf(other->hue - hue);
            if (other->life_scale && fminf(difference, 360.0f - difference) < 40.0f) {
                distinct = false;
                break;
            }
        }
        if (distinct) {
            return hue;
        }
    }
    return start * (360.0f / WEAVE_HUES);
}

static void start_weave_thread(unsigned index, unsigned surface, unsigned arc)
{
    weave_thread_t *thread = &effect.threads[index];
    const float hue = weave_birth_hue(index);
    *thread = (weave_thread_t){
        .surface = surface,
        .route = arc | ((random_value() & 1U) ? REVERSE : 0),
        .life_scale = 80 + random_value() % 41,
        .hue = hue,
    };
}

static void reset_weave(void)
{
    const unsigned surface = random_value() % SURFACE_COUNT;
    const unsigned start = random_value() % ARC_COUNT;
    for (unsigned i = 0; i < WEAVE_THREADS; ++i) {
        start_weave_thread(i, (surface + i) % SURFACE_COUNT, (start + i * (ARC_COUNT / WEAVE_THREADS)) % ARC_COUNT);
    }
}

static void restart_weave_thread(unsigned index)
{
    const unsigned surface = random_value() % SURFACE_COUNT;
    const unsigned arc = random_value() % ARC_COUNT;
    start_weave_thread(index, surface, arc);
}

static void tick_weave_thread(unsigned index, unsigned steps, unsigned hold)
{
    weave_thread_t *thread = &effect.threads[index];
    if (!thread->life_scale) {
        restart_weave_thread(index);
    }
    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        for (unsigned pixel = 0; pixel < GRAPH_PIXELS; ++pixel) {
            thread->trace[ring][pixel] = thread->trace[ring][pixel] * hold / 256U;
        }
    }
    if (thread->fading) {
        if (++thread->fade_frames >= TUNING(WEAVE_FADE_TICKS)) {
            restart_weave_thread(index);
        }
        return;
    }

    ++thread->age;
    const float lifetime = TUNING(WEAVE_LIFETIME_TICKS) * thread->life_scale / 100.0f;
    for (unsigned i = 0; i < steps; ++i) {
        if (thread->step >= arc_length(route_arc(thread->surface, thread->route))) {
            if (lifetime > 0.0f && thread->age >= lifetime) {
                thread->fading = true;
                return;
            }
            const bool cross = thread->turn_at_node ||
                               random_value() % 65536 < 65536.0f * TUNING(WEAVE_CROSS_CHANCE);
            weave_cross_junction(thread, cross);
        }
        const graph_pixel_t p = route_pixel(thread->surface, thread->route, thread->step++);
        thread->trace[p.ring][p.pixel] = 255 - (steps - 1 - i) * (unsigned)TUNING(WEAVE_STEP_FADE);
    }
}

static void tick_weave(void)
{
    const unsigned active = TUNING(WEAVE_THREAD_COUNT);
    const unsigned steps = effect.sound > TUNING(WEAVE_SOUND_THRESHOLD) ?
                           TUNING(WEAVE_SOUND_STEPS) : TUNING(WEAVE_IDLE_STEPS);
    const unsigned hold = TUNING(WEAVE_TRAIL_HOLD);
    for (unsigned i = 0; i < WEAVE_THREADS; ++i) {
        weave_thread_t *thread = &effect.threads[i];
        if (i < active) {
            tick_weave_thread(i, steps, hold);
        } else if (thread->life_scale) {
            memset(thread, 0, sizeof(*thread));
        }
    }
}

static ws2815_pixel_t hue_color(float hue, float saturation)
{
    static const uint8_t color_wheel[7][3] = {
        {1, 0, 0}, {1, 1, 0}, {0, 1, 0}, {0, 1, 1}, {0, 0, 1}, {1, 0, 1}, {1, 0, 0},
    };
    const float position = hue / 60.0f;
    const unsigned sector = (unsigned)position % 6;
    const float mix = position - (unsigned)position;
    uint8_t rgb[3];
    for (unsigned channel = 0; channel < 3; ++channel) {
        const float value = color_wheel[sector][channel] * (1.0f - mix) + color_wheel[sector + 1][channel] * mix;
        rgb[channel] = 130.0f * (1.0f - saturation + value * saturation);
    }
    return (ws2815_pixel_t){.red = rgb[0], .green = rgb[1], .blue = rgb[2]};
}

static void render_weave(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    const unsigned active = TUNING(WEAVE_THREAD_COUNT);
    for (unsigned i = 0; i < active; ++i) {
        const weave_thread_t *thread = &effect.threads[i];
        const ws2815_pixel_t color = hue_color(thread->hue, TUNING(WEAVE_SATURATION));
        const float fade = thread->fading ?
                           clamp(1.0f - thread->fade_frames / fmaxf(1.0f, TUNING(WEAVE_FADE_TICKS))) : 1.0f;
        for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
            for (unsigned pixel = 0; pixel < GRAPH_PIXELS; ++pixel) {
                const uint8_t trace = thread->trace[ring][pixel];
                if (trace) {
                    const float value = trace / 255.0f;
                    const float shine = clamp((value - TUNING(WEAVE_HEAD_THRESHOLD)) * 3.8f) * TUNING(WEAVE_HEAD_GLOW);
                    light(frame, (graph_pixel_t){ring, pixel}, (color.red * value + shine) * fade,
                          (color.green * value + shine) * fade, (color.blue * value + shine) * fade);
                }
            }
        }
    }
}

static float spotlight_dot(spatial_point_t first, spatial_point_t second)
{
    return first.x * second.x + first.y * second.y + first.z * second.z;
}

static spatial_point_t spotlight_direction(float azimuth, float elevation)
{
    const float horizontal = cosf(elevation);
    return (spatial_point_t){horizontal * cosf(azimuth), horizontal * sinf(azimuth), sinf(elevation)};
}

static spatial_point_t spotlight_target(spatial_point_t axis)
{
    spatial_point_t target;
    do {
        const float azimuth = (random_value() & 0xffff) * (6.2831853f / 65536.0f);
        const float z = (random_value() & 0xffff) / 32768.0f - 1.0f;
        const float horizontal = sqrtf(1.0f - z * z);
        target = (spatial_point_t){horizontal * cosf(azimuth), horizontal * sinf(azimuth), z};
    } while (fabsf(spotlight_dot(axis, target)) > 0.97f);
    return target;
}

static void tick_spotlight(uint8_t sound)
{
    spotlight_t *spot = &effect.spotlight;
    const float volume = fmaxf(0.0f, (sound / 255.0f - 0.035f) / 0.965f);
    const float level = clamp(fmaxf(volume, spot->impulse) * TUNING(SPOTLIGHT_SOUND_GAIN));
    const float response = TUNING(SPOTLIGHT_RESPONSE);
    spot->sound += (level - spot->sound) * (level > spot->sound ? response : 0.42f * response);
    spot->impulse *= 0.72f;

    const float step = TUNING(SPOTLIGHT_ROTATION_STEP);
    if (TUNING(SPOTLIGHT_MOTION_MODE) >= 0.5f) {
        if (!spot->beacon) {
            spot->azimuth = atan2f(spot->axis.y, spot->axis.x);
        }
        spot->azimuth += step;
        if (spot->azimuth >= 6.2831853f) {
            spot->azimuth -= 6.2831853f;
        }
        const float wanted = TUNING(SPOTLIGHT_BEACON_ELEVATION) * (3.1415927f / 180.0f);
        const float elevation = asinf(fminf(1.0f, fmaxf(-1.0f, spot->axis.z)));
        spot->axis = spotlight_direction(spot->azimuth, elevation + fmaxf(-step, fminf(step, wanted - elevation)));
        spot->beacon = true;
        return;
    }

    if (spot->beacon) {
        spot->target = spotlight_target(spot->axis);
        spot->beacon = false;
    }
    const float cosine = fminf(1.0f, fmaxf(-1.0f, spotlight_dot(spot->axis, spot->target)));
    const float angle = acosf(cosine);
    if (angle <= step) {
        spot->axis = spot->target;
        spot->target = spotlight_target(spot->axis);
    } else {
        // Move at constant angular speed along the great circle toward the target.
        const float sine = sinf(angle);
        const float first = sinf(angle - step) / sine;
        const float second = sinf(step) / sine;
        spot->axis = (spatial_point_t){spot->axis.x * first + spot->target.x * second,
                                     spot->axis.y * first + spot->target.y * second,
                                     spot->axis.z * first + spot->target.z * second};
        const float inverse_length = 1.0f / sqrtf(spotlight_dot(spot->axis, spot->axis));
        spot->axis.x *= inverse_length;
        spot->axis.y *= inverse_length;
        spot->axis.z *= inverse_length;
    }
}

static void render_spotlight(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    const spotlight_t *spot = &effect.spotlight;
    const float quiet = TUNING(SPOTLIGHT_QUIET_DIAMETER);
    const float diameter = quiet + (TUNING(SPOTLIGHT_SOUND_DIAMETER) - quiet) * spot->sound;
    const float cutoff = cosf(diameter * (3.1415927f / 360.0f));
    const float slope = 1.0f / (1.0f - cutoff);
    const float falloff = TUNING(SPOTLIGHT_EDGE_FALLOFF);
    const float glow = 132.0f * TUNING(SPOTLIGHT_BEAM_GLOW) * (0.20f + 0.80f * spot->sound);
    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        const spatial_point_t *points = spatial_ring_points(ring);
        for (unsigned i = 0; i < GRAPH_PIXELS; ++i) {
            const float cosine = spotlight_dot(spot->axis, points[i]);
            if (cosine <= cutoff) {
                continue;
            }
            const float radial = clamp((cosine - cutoff) * slope);
            const float halo = fminf(255.0f, glow * radial * (1.0f - falloff * (1.0f - radial)));
            const float core = clamp((radial - 0.8f) / 0.15f);
            const float blend = core * core * (3.0f - 2.0f * core);
            const float brightness = halo + (255.0f - halo) * blend;
            light(frame, (graph_pixel_t){ring, i}, brightness, 0.90f * brightness, 0.72f * brightness);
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

static uint8_t route_between(unsigned start, unsigned end)
{
    for (unsigned i = 0; i < ARC_COUNT; ++i) {
        const graph_arc_t *arc = &GRAPH_ARCS[SURFACE_OUTER][i];
        if (arc->start == start && arc->end == end) {
            return i;
        }
        if (arc->end == start && arc->start == end) {
            return i | REVERSE;
        }
    }
    return UINT8_MAX;
}

static void start_asteroid(float strength)
{
    static const unsigned EQUATOR[] = {NODE_YELLOW, NODE_VIOLET, NODE_GREEN, NODE_CYAN};
    for (unsigned i = 0; i < ASTEROID_COUNT; ++i) {
        asteroid_t *asteroid = &effect.asteroids[i];
        if (!asteroid->active) {
            const unsigned node = EQUATOR[random_value() % (sizeof(EQUATOR) / sizeof(EQUATOR[0]))];
            const uint8_t upper = route_between(NODE_TOP, node);
            const uint8_t lower = route_between(node, NODE_BOTTOM);
            if (upper != UINT8_MAX && lower != UINT8_MAX) {
                *asteroid = (asteroid_t){.route = {upper, lower}, .active = true, .distance = -1.0f, .strength = strength};
            }
            return;
        }
    }
}

static const float ASTEROID_HEAD_WIDTH = 3.0f;

static void tick_asteroids(void)
{
    const float speed = TUNING(STARS_ASTEROID_SPEED);
    const float tail = fmaxf(ASTEROID_HEAD_WIDTH, TUNING(STARS_ASTEROID_TRAIL));
    for (unsigned i = 0; i < ASTEROID_COUNT; ++i) {
        asteroid_t *asteroid = &effect.asteroids[i];
        if (!asteroid->active) {
            continue;
        }
        const float end = route_span(asteroid->route[0]) + route_span(asteroid->route[1]);
        if (asteroid->distance < 0.0f) {
            asteroid->distance = 0.0f;
        } else {
            const float next = asteroid->distance + speed * (0.82f + 0.55f * asteroid->strength);
            asteroid->distance = asteroid->distance < end && next > end ? end : next;
            if (asteroid->distance >= end + tail) {
                asteroid->active = false;
            }
        }
    }
}

static void render_asteroids(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    const float tail = TUNING(STARS_ASTEROID_TRAIL);
    uint8_t mask[GRAPH_RINGS][GRAPH_PIXELS];
    for (unsigned i = 0; i < ASTEROID_COUNT; ++i) {
        const asteroid_t *asteroid = &effect.asteroids[i];
        if (!asteroid->active || asteroid->distance < 0.0f) {
            continue;
        }
        memset(mask, 0, sizeof(mask));
        render_route_light(mask, asteroid->route[0], asteroid->distance, ASTEROID_HEAD_WIDTH, tail);
        render_route_light(mask, asteroid->route[1], asteroid->distance - route_span(asteroid->route[0]),
                           ASTEROID_HEAD_WIDTH, tail);
        const float strength = TUNING(STARS_ASTEROID_GLOW) * (0.55f + 0.45f * asteroid->strength);
        for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
            for (unsigned pixel = 0; pixel < GRAPH_PIXELS; ++pixel) {
                if (mask[ring][pixel]) {
                    const float level = mask[ring][pixel] / 255.0f;
                    const float glow = strength * level;
                    light(frame, (graph_pixel_t){ring, pixel}, 196.0f * glow, (104.0f + 60.0f * level) * glow,
                          (21.0f + 104.0f * level) * glow);
                }
            }
        }
    }
}

enum { STARS_CYCLE_US = 30000000, STARS_TRANSITION_US = 1500000 };

static void reset_stars(int64_t now)
{
    const bool replacing = effect.stars_started_at != 0;
    effect.stars_started_at = now;
    for (unsigned surface = 0; surface < SURFACE_COUNT; ++surface) {
        for (unsigned arc = 0; arc < ARC_COUNT; ++arc) {
            uint8_t *offset = &effect.star_offsets[surface][arc];
            const unsigned length = arc_length(&GRAPH_ARCS[surface][arc]);
            *offset = replacing ? (*offset + 1 + random_value() % (length - 1)) % length :
                                  random_value() % length;
        }
    }
}

static void tick_constellations(uint8_t sound)
{
    const int64_t now = esp_timer_get_time();
    if (now - effect.stars_started_at >= STARS_CYCLE_US) {
        reset_stars(now);
    }
    const float decay = 1.0f / TUNING(STARS_LIFE_TICKS);
    for (unsigned surface = 0; surface < SURFACE_COUNT; ++surface) {
        for (unsigned i = 0; i < ARC_COUNT; ++i) {
            effect.links[surface][i] = fmaxf(0.0f, effect.links[surface][i] - decay);
        }
    }
    if (every(TUNING(STARS_IDLE_INTERVAL))) {
        add_constellation();
    }

    tick_asteroids();
    const float gate = TUNING(STARS_SOUND_THRESHOLD);
    const float level = clamp((sound / 255.0f - gate) / (1.0f - gate));
    effect.accent = fmaxf(effect.accent, 0.72f * clamp(2.0f * level));
    if (level == 0.0f) {
        effect.spawn = 0.0f;
    } else {
        effect.spawn += TUNING(STARS_SOUND_SPAWN) * clamp(2.0f * level);
        if (effect.spawn >= 1.0f) {
            effect.spawn -= 1.0f;
            start_asteroid(sound / 255.0f);
        }
    }
}

static void render_constellations(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    const int64_t age = esp_timer_get_time() - effect.stars_started_at;
    const float envelope = clamp(fminf(age, STARS_CYCLE_US - age) / STARS_TRANSITION_US);
    const float flash = effect.accent * TUNING(STARS_FLASH_GAIN) * envelope;
    for (unsigned surface = 0; surface < SURFACE_COUNT; ++surface) {
        for (unsigned i = 0; i < ARC_COUNT; ++i) {
            const graph_arc_t *arc = &GRAPH_ARCS[surface][i];
            const unsigned length = arc_length(arc);
            const float phase = TUNING(STARS_TWINKLE_SPEED) * effect.frame + 2.7f * i + surface;
            const float floor = TUNING(STARS_STAR_FLOOR);
            const unsigned offset = effect.star_offsets[surface][i];
            const float twinkle = floor + (1.0f - floor) * (0.5f + 0.5f * sinf(phase));
            const float center = twinkle * envelope * TUNING(STARS_STAR_GLOW);
            const float companion = twinkle * envelope * TUNING(STARS_NODE_GLOW);
            const unsigned secondary = (offset + length / 2) % length;
            light(frame, arc_pixel(arc, offset), 27.0f * center + 112.0f * flash,
                  31.0f * center + 120.0f * flash, 54.0f * center + 143.0f * flash);
            light(frame, arc_pixel(arc, secondary), 11.0f * companion + 27.0f * flash,
                  15.0f * companion + 32.0f * flash, 22.0f * companion + 42.0f * flash);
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
    const float depth = TUNING(COMPASS_SWEEP_DEPTH);
    struct {
        float center, inverse_width, brightness;
    } bands[AUDIO_BANDS];
    for (unsigned band = 0; band < AUDIO_BANDS; ++band) {
        const float level = clamp(effect.bands[band] / 255.0f * effect_tuning_frame[TUNE_COMPASS_BASS_GAIN + band]);
        bands[band].center = (band - 1.0f) * TUNING(COMPASS_BAND_SPACING);
        bands[band].inverse_width = 1.0f / (TUNING(COMPASS_BAND_WIDTH) + TUNING(COMPASS_SOUND_WIDTH) * level);
        bands[band].brightness = TUNING(COMPASS_IDLE_GLOW) + TUNING(COMPASS_SOUND_GLOW) * level;
    }
    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        const spatial_point_t *points = spatial_ring_points(ring);
        for (unsigned i = 0; i < GRAPH_PIXELS; ++i) {
            const graph_pixel_t p = {ring, i};
            const float height = RING_HEIGHTS[ring][i] * (1.0f / OUTER_RADIUS);
            const float sweep = 1.0f - depth * (1.0f - points[i].x * dx - points[i].y * dy);
            for (unsigned band = 0; band < AUDIO_BANDS; ++band) {
                const float palette = glow_with_inverse_width(height - bands[band].center, bands[band].inverse_width);
                if (palette > 0.0f) {
                    const float amount = palette * bands[band].brightness * sweep;
                    light(frame, p, BAND_COLORS[band][0] * amount, BAND_COLORS[band][1] * amount,
                          BAND_COLORS[band][2] * amount);
                }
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
            const unsigned angle = (uint16_t)(graph_ring_angle(ring, i) + ring * (unsigned)TUNING(IMPRINT_RING_OFFSET));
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

static const float PENDULUM_QUARTER_TURN = 1.5707963f;

static void reset_pendulum(void)
{
    uint8_t routes[ARC_COUNT];
    const unsigned count = outgoing_routes(SURFACE_OUTER, NODE_BOTTOM, routes);
    const uint8_t first = routes[random_value() % count];
    const unsigned ring = route_arc(SURFACE_OUTER, first)->ring;
    unsigned side = 0;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t lower = routes[i];
        const graph_arc_t *arc = route_arc(SURFACE_OUTER, lower);
        if (arc->ring != ring) {
            continue;
        }
        const unsigned equator = lower & REVERSE ? arc->start : arc->end;
        uint8_t continuations[ARC_COUNT];
        const unsigned continuation_count = outgoing_routes(SURFACE_OUTER, equator, continuations);
        for (unsigned j = 0; j < continuation_count; ++j) {
            const uint8_t upper = continuations[j];
            const graph_arc_t *next = route_arc(SURFACE_OUTER, upper);
            const unsigned destination = upper & REVERSE ? next->start : next->end;
            if (next->ring == ring && destination == NODE_TOP) {
                effect.pendulum.route[side][0] = lower;
                effect.pendulum.route[side][1] = upper;
                ++side;
                break;
            }
        }
    }
}

static float pendulum_energy(const pendulum_t *pendulum, float frequency)
{
    const float speed = pendulum->velocity / frequency;
    return 1.0f - cosf(pendulum->angle) + 0.5f * speed * speed;
}

static void pendulum_set_energy(pendulum_t *pendulum, float frequency, float energy)
{
    const float potential = 1.0f - cosf(pendulum->angle);
    const float speed = frequency * sqrtf(2.0f * fmaxf(0.0f, energy - potential));
    const float direction = pendulum->velocity == 0.0f ? -pendulum->angle : pendulum->velocity;
    pendulum->velocity = direction < 0.0f ? -speed : speed;
}

static void pendulum_accent(uint8_t strength)
{
    pendulum_t *pendulum = &effect.pendulum;
    const float frequency = TUNING(PENDULUM_IDLE_STEP);
    const float boost = 3.0f * TUNING(PENDULUM_CLAP_RANGE) * clamp(strength / 64.0f);
    pendulum_set_energy(pendulum, frequency, fminf(4.0f, pendulum_energy(pendulum, frequency) + boost));
}

static void update_pendulum_energy(pendulum_t *pendulum, float frequency)
{
    const float idle = TUNING(PENDULUM_IDLE_RANGE);
    const float idle_energy = 1.0f - cosf(idle * PENDULUM_QUARTER_TURN);
    const float drive = clamp(TUNING(PENDULUM_SOUND_DRIVE) * effect.sound);
    const float target = idle_energy + (2.6f - idle_energy) * drive;
    const unsigned elapsed = effect.frame - pendulum->last_bottom_frame;
    const float excess = fmaxf(0.0f, pendulum_energy(pendulum, frequency) - target);
    pendulum_set_energy(pendulum, frequency, target + excess * powf(TUNING(PENDULUM_RANGE_HOLD), elapsed));
    pendulum->last_bottom_frame = effect.frame;
}

static void tick_pendulum(void)
{
    pendulum_t *pendulum = &effect.pendulum;
    const float frequency = TUNING(PENDULUM_IDLE_STEP);
    if (effect.frame == 1) {
        update_pendulum_energy(pendulum, frequency);
    }

    // Between bottom crossings, gravity alone controls the motion unless sound adds a kick.
    const float previous_angle = pendulum->angle;
    const float half_gravity = 0.5f * frequency * frequency;
    pendulum->velocity -= half_gravity * sinf(pendulum->angle);
    pendulum->angle = remainderf(pendulum->angle + pendulum->velocity, 4.0f * PENDULUM_QUARTER_TURN);
    pendulum->velocity -= half_gravity * sinf(pendulum->angle);
    if (fabsf(previous_angle) < PENDULUM_QUARTER_TURN &&
        ((previous_angle < 0.0f && pendulum->angle >= 0.0f) ||
         (previous_angle > 0.0f && pendulum->angle <= 0.0f))) {
        update_pendulum_energy(pendulum, frequency);
    }
}

static void render_pendulum(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    const pendulum_t *pendulum = &effect.pendulum;
    const float travel = pendulum->angle / PENDULUM_QUARTER_TURN;
    const float velocity = pendulum->velocity / (1.4142136f * TUNING(PENDULUM_IDLE_STEP));
    const float tail = TUNING(PENDULUM_TRAIL_OFFSET) * fmaxf(-1.0f, fminf(1.0f, velocity));
    const float core_width = 1.0f / TUNING(PENDULUM_CORE_WIDTH);
    const float trail_width = 1.0f / TUNING(PENDULUM_TRAIL_WIDTH);
    const float core_glow = TUNING(PENDULUM_CORE_GLOW);
    const float trail_glow = TUNING(PENDULUM_TRAIL_GLOW);
    for (unsigned surface = 0; surface < SURFACE_COUNT; ++surface) {
        for (unsigned side = 0; side < 2; ++side) {
            const float direction = side == 0 ? 1.0f : -1.0f;
            for (unsigned quarter = 0; quarter < 2; ++quarter) {
                const uint8_t route = pendulum->route[side][quarter];
                const unsigned length = arc_length(route_arc(surface, route));
                for (unsigned i = 0; i < length; ++i) {
                    const float position = direction * (quarter + i / (float)(length - 1));
                    const float offset = remainderf(position - travel, 4.0f);
                    const float core = glow_with_inverse_width(offset, core_width);
                    const float trace = glow_with_inverse_width(remainderf(offset + tail, 4.0f), trail_width) *
                                        (1.0f - core) * trail_glow;
                    if (core > 0.0f || trace > 0.0f) {
                        light(frame, route_pixel(surface, route, i), 116.0f * core * core_glow + 20.0f * trace,
                              143.0f * core * core_glow + 75.0f * trace, 155.0f * core * core_glow + 99.0f * trace);
                    }
                }
            }
        }
    }
}

static void tick_equator(uint8_t sound)
{
    enum { CLAP_DIRECTION_FRAMES = 32, FORWARD_CONFIRM_FRAMES = 3 };
    equator_t *equator = &effect.equator;
    const float raw = sound / 255.0f;
    const float continuous = clamp(raw * TUNING(EQUATOR_VOLUME_GAIN));
    const float level = fmaxf(continuous, equator->impulse);
    equator->volume += (level - equator->volume) * (level > equator->volume ? 0.27f : 0.095f);

    const float quiet = TUNING(EQUATOR_QUIET_ROTATION);
    const float sound_speed = TUNING(EQUATOR_SOUND_ROTATION);
    if (equator->impulse > 0.0f) {
        const float limit = fmaxf(quiet, sound_speed);
        const float previous = equator->clap_wait ? equator->clap_speed : quiet;
        const float kick = (limit - quiet) * (0.23f + 0.77f * equator->impulse);
        equator->clap_speed = fminf(limit, fmaxf(previous, fabsf(equator->rotation)) + kick);
        equator->clap_forward = equator->rotation == 0.0f ? equator->forward : equator->rotation > 0.0f;
        equator->clap_wait = CLAP_DIRECTION_FRAMES;
        equator->forward_frames = 0;
    }

    float target;
    if (equator->clap_wait) {
        // The microphone's RMS envelope still includes the clap after the impulse event.
        equator->rotation_volume *= 0.905f;
        target = equator->clap_forward ? equator->clap_speed : -equator->clap_speed;
        equator->clap_speed = quiet + (equator->clap_speed - quiet) * 0.93f;
        --equator->clap_wait;
    } else {
        equator->rotation_volume += (continuous - equator->rotation_volume) *
                                     (continuous > equator->rotation_volume ? 0.27f : 0.095f);
        const float threshold = TUNING(EQUATOR_REVERSE_THRESHOLD);
        if (continuous >= threshold && equator->rotation_volume >= threshold) {
            if (!equator->forward && ++equator->forward_frames >= FORWARD_CONFIRM_FRAMES) {
                equator->forward = true;
            }
        } else {
            equator->forward_frames = 0;
            if (equator->rotation_volume < 0.60f * threshold) {
                equator->forward = false;
            }
        }
        target = equator->forward ? quiet + (sound_speed - quiet) * equator->rotation_volume : -quiet;
    }
    equator->rotation += (target - equator->rotation) * TUNING(EQUATOR_ROTATION_RESPONSE);
    effect.phase += equator->rotation;
    if (effect.phase < 0.0f) {
        effect.phase += 6.2831853f;
    } else if (effect.phase >= 6.2831853f) {
        effect.phase -= 6.2831853f;
    }

    equator->flash *= TUNING(EQUATOR_FLASH_HOLD);
    if (equator->flash_wait) {
        --equator->flash_wait;
    }
    const float loud = TUNING(EQUATOR_LOUD_THRESHOLD);
    const float flash_impulse = equator->impulse * 64.0f >= TUNING(EQUATOR_CLAP_THRESHOLD) ? equator->impulse : 0.0f;
    if (!equator->flash_wait && (flash_impulse > 0.0f || raw >= loud)) {
        const float strength = fmaxf(flash_impulse, clamp((raw - loud) / (1.0f - loud)));
        equator->flash = 0.52f + 0.48f * strength;
        equator->flash_wait = TUNING(EQUATOR_FLASH_INTERVAL);
    }
    equator->impulse = 0.0f;
}

static void render_equator(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    const equator_t *equator = &effect.equator;
    const float quiet = TUNING(EQUATOR_QUIET_GLOW);
    const float brightness = quiet + (TUNING(EQUATOR_SOUND_GLOW) - quiet) * equator->volume;
    const unsigned lobes = TUNING(EQUATOR_LOBES);
    const float sharpness = TUNING(EQUATOR_PATTERN_SHARPNESS);
    const float color_offset = TUNING(EQUATOR_COLOR_OFFSET) * (6.2831853f / 360.0f);
    for (unsigned i = 0; i < GRAPH_PIXELS; ++i) {
        const float angle = graph_ring_angle(HORIZONTAL_RING, i) * (6.2831853f / 65536.0f) - effect.phase;
        const float wave = 0.5f + 0.5f * cosf(lobes * angle);
        const float crest = wave * (1.0f - sharpness * (1.0f - wave)) * brightness;
        const float palette = 0.5f + 0.5f * cosf(angle + color_offset);
        const float cyan = crest * (1.0f - palette);
        const float violet = crest * palette;
        const float highlight = 0.5f + 0.5f * cosf(lobes * angle - 1.2f);
        const float gold = highlight * highlight * highlight * highlight * 0.36f * brightness;
        light(frame, (graph_pixel_t){HORIZONTAL_RING, i}, 8.0f * cyan + 91.0f * violet + 155.0f * gold,
              124.0f * cyan + 19.0f * violet + 83.0f * gold, 133.0f * cyan + 144.0f * violet + 11.0f * gold);
    }

    if (equator->flash < 0.002f) {
        return;
    }
    const float start = TUNING(EQUATOR_POLE_START);
    const float brightness_flash = equator->flash * TUNING(EQUATOR_POLE_GLOW);
    for (unsigned ring = 0; ring < HORIZONTAL_RING; ++ring) {
        for (unsigned pixel = 0; pixel < GRAPH_PIXELS; ++pixel) {
            const float height = RING_HEIGHTS[ring][pixel] / (float)OUTER_RADIUS;
            const float cap = clamp((fabsf(height) - start) / (1.0f - start));
            if (cap > 0.0f) {
                const float glow = cap * (0.35f + 0.65f * cap) * brightness_flash;
                if (height > 0.0f) {
                    light(frame, (graph_pixel_t){ring, pixel}, 245.0f * glow, 201.0f * glow, 131.0f * glow);
                } else {
                    light(frame, (graph_pixel_t){ring, pixel}, 112.0f * glow, 185.0f * glow, 245.0f * glow);
                }
            }
        }
    }
}

static void tick_spectral_rings(const uint8_t bands[AUDIO_BANDS], uint8_t idle_speed, uint8_t sound_speed,
                                float frame_ticks)
{
    const float idle[GRAPH_RINGS] = {TUNING(SPECTRAL_RINGS_BASS_ROTATION), TUNING(SPECTRAL_RINGS_MID_ROTATION),
                                    TUNING(SPECTRAL_RINGS_TREBLE_ROTATION)};
    const float gain[GRAPH_RINGS] = {TUNING(SPECTRAL_RINGS_BASS_GAIN), TUNING(SPECTRAL_RINGS_MID_GAIN),
                                    TUNING(SPECTRAL_RINGS_TREBLE_GAIN)};
    const float gate = TUNING(SPECTRAL_RINGS_BAND_GATE);
    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        spectral_ring_t *state = &effect.spectral_rings[ring];
        const float input = clamp((bands[ring] / 255.0f - gate) * gain[ring] / (1.0f - gate));
        const float response = input > state->level ? TUNING(SPECTRAL_RINGS_ATTACK) : TUNING(SPECTRAL_RINGS_RELEASE);
        state->level += (input - state->level) * (1.0f - powf(1.0f - response, frame_ticks));
        const float speed = idle_speed + ((float)sound_speed - idle_speed) * state->level;
        state->phase += (idle[ring] + TUNING(SPECTRAL_RINGS_SOUND_ROTATION) * state->level) * speed * frame_ticks / 100.0f;
        if (state->phase >= 6.2831853f) {
            state->phase -= 6.2831853f;
        }
    }
}

static bool spectral_ring_is_inner(unsigned ring, unsigned pixel)
{
    return pixel >= INNER_BOUNDS[ring][0] && pixel <= INNER_BOUNDS[ring][1];
}

enum {
    SPECTRAL_ANGLE_STEPS = 65536,
    SPECTRAL_PATTERN_SAMPLES = 128,
    SPECTRAL_SAMPLE_STEP = SPECTRAL_ANGLE_STEPS / SPECTRAL_PATTERN_SAMPLES,
    SPECTRAL_SHAPE_SCALE = 4096,
    SPECTRAL_COLOR_SCALE = 256,
};

typedef struct {
    uint16_t crest, trail;
} spectral_shape_t;

typedef struct {
    unsigned red, green, blue;
} spectral_color_t;

static const spectral_shape_t *spectral_pattern_samples(float sharpness)
{
    static spectral_shape_t samples[SPECTRAL_PATTERN_SAMPLES + 1];
    static float cached_sharpness = -1.0f;
    if (cached_sharpness != sharpness) {
        for (unsigned i = 0; i < SPECTRAL_PATTERN_SAMPLES; ++i) {
            const float angle = i * (6.2831853f / SPECTRAL_PATTERN_SAMPLES);
            const float crest = 0.5f + 0.5f * cosf(angle);
            const float body = crest * (1.0f - sharpness * (1.0f - crest));
            const float shifted = 0.5f + 0.5f * cosf(angle - 1.15f);
            const float trail = shifted * shifted * shifted;
            samples[i] = (spectral_shape_t){body * SPECTRAL_SHAPE_SCALE + 0.5f,
                                           trail * SPECTRAL_SHAPE_SCALE + 0.5f};
        }
        samples[SPECTRAL_PATTERN_SAMPLES] = samples[0];
        cached_sharpness = sharpness;
    }
    return samples;
}

static spectral_color_t spectral_color(ws2815_pixel_t color, float brightness)
{
    const float scale = brightness * SPECTRAL_COLOR_SCALE;
    // The installed strips swap red and green relative to the driver.
    return (spectral_color_t){color.green * scale + 0.5f, color.red * scale + 0.5f, color.blue * scale + 0.5f};
}

static uint8_t spectral_channel(unsigned value)
{
    value /= SPECTRAL_SHAPE_SCALE * SPECTRAL_COLOR_SCALE;
    return value > UINT8_MAX ? UINT8_MAX : value;
}

static ws2815_pixel_t spectral_ring_pattern(const spectral_shape_t *samples, uint16_t wave,
                                           spectral_color_t core, spectral_color_t tail)
{
    const unsigned index = wave / SPECTRAL_SAMPLE_STEP;
    const unsigned after = wave % SPECTRAL_SAMPLE_STEP;
    const unsigned before = SPECTRAL_SAMPLE_STEP - after;
    const spectral_shape_t a = samples[index];
    const spectral_shape_t b = samples[index + 1];
    const unsigned body = (a.crest * before + b.crest * after + SPECTRAL_SAMPLE_STEP / 2) / SPECTRAL_SAMPLE_STEP;
    const unsigned trail = (a.trail * before + b.trail * after + SPECTRAL_SAMPLE_STEP / 2) / SPECTRAL_SAMPLE_STEP;
    return (ws2815_pixel_t){spectral_channel(core.red * body + tail.red * trail),
                           spectral_channel(core.green * body + tail.green * trail),
                           spectral_channel(core.blue * body + tail.blue * trail)};
}

static void render_spectral_rings(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    static const float hues[GRAPH_RINGS] = {29.0f, 176.0f, 276.0f};
    const spectral_shape_t *samples = spectral_pattern_samples(TUNING(SPECTRAL_RINGS_SHARPNESS));
    const int lobes = (int)TUNING(SPECTRAL_RINGS_LOBES);
    const float angle_scale = SPECTRAL_ANGLE_STEPS / 6.2831853f;
    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        const spectral_ring_t *state = &effect.spectral_rings[ring];
        const float quiet = TUNING(SPECTRAL_RINGS_QUIET_GLOW);
        const float brightness = quiet + (TUNING(SPECTRAL_RINGS_SOUND_GLOW) - quiet) * state->level;
        const spectral_color_t core = spectral_color(hue_color(hues[ring], 0.90f), brightness);
        const spectral_color_t tail = spectral_color(hue_color(hues[ring] + TUNING(SPECTRAL_RINGS_HUE_SHIFT), 0.85f),
                                                    brightness * TUNING(SPECTRAL_RINGS_TRAIL_GLOW));
        const int phase = (int)(state->phase * angle_scale + 0.5f);
        const int ring_offset = (int)(0.6f * ring * angle_scale + 0.5f);
        for (unsigned pixel = 0; pixel < GRAPH_PIXELS; ++pixel) {
            const int angle = graph_ring_angle(ring, pixel) + ring_offset;
            const int offset = spectral_ring_is_inner(ring, pixel) ? phase : -phase;
            ws2815_pixel_t color = spectral_ring_pattern(samples, (angle + offset) * lobes, core, tail);
            if (ring == HORIZONTAL_RING && pixel == graph_horizontal_shared_pixel()) {
                // One wired address illuminates both LEDs. Use the brighter of the two passes.
                const ws2815_pixel_t inner = spectral_ring_pattern(samples, (angle + phase) * lobes, core, tail);
                if (inner.red + inner.green + inner.blue > color.red + color.green + color.blue) {
                    color = inner;
                }
            }
            frame[ring][pixel] = color;
        }
    }
}

static void tick_plane_sweep(uint8_t idle_speed, uint8_t sound_speed, float frame_ticks)
{
    const float step = 0.0005f * frame_ticks;
    effect.phase = effect.phase >= 1.0f ? 0.0f :
        fminf(1.0f, effect.phase + step * idle_speed / TUNING(PLANE_IDLE_SECONDS));
    const float shot_step = step * sound_speed / TUNING(PLANE_SHOT_SECONDS);
    for (unsigned i = 0; i < PLANE_SHOTS; ++i) {
        plane_shot_t *shot = &effect.plane_shots[i];
        if (shot->active) {
            if (shot->progress >= 1.0f) {
                shot->active = false;
            } else {
                shot->progress = fminf(1.0f, shot->progress + shot_step);
            }
        }
    }
}

static uint8_t add_plane_channel(unsigned current, unsigned center, unsigned edge,
                                 unsigned peak, unsigned tail, unsigned intensity)
{
    const unsigned value = current + (center * peak + edge * tail) * intensity / (255 * 255);
    return value > 255 ? 255 : value;
}

static void add_plane_band(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS], unsigned ring_count, int height,
                           unsigned front_width, unsigned tail_width,
                           ws2815_pixel_t center, ws2815_pixel_t edge, unsigned intensity)
{
    const unsigned core = front_width / 4;
    for (unsigned ring = 0; ring < ring_count; ++ring) {
        for (unsigned pixel = 0; pixel < GRAPH_PIXELS; ++pixel) {
            const int offset = RING_HEIGHTS[ring][pixel] - height;
            const unsigned width = offset < 0 && ring != HORIZONTAL_RING ? tail_width : front_width;
            const unsigned distance = abs(offset);
            if (distance >= width) {
                continue;
            }
            const unsigned t = distance <= core ? 255 : (width - distance) * 255 / (width - core);
            const unsigned glow = t * t * (765 - 2 * t) / (255 * 255);
            const unsigned peak = glow * glow / 255;
            const unsigned tail = glow - peak;
            ws2815_pixel_t *color = &frame[ring][pixel];
            // Match the installed strips' red and green channel order.
            color->red = add_plane_channel(color->red, center.green, edge.green, peak, tail, intensity);
            color->green = add_plane_channel(color->green, center.red, edge.red, peak, tail, intensity);
            color->blue = add_plane_channel(color->blue, center.blue, edge.blue, peak, tail, intensity);
        }
    }
}

static void keep_plane_equator_junctions(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    for (unsigned surface = 0; surface < SURFACE_COUNT; ++surface) {
        junction_color_t nodes[NODE_COUNT] = {0};
        for (unsigned i = 0; i < ARC_COUNT; ++i) {
            const graph_arc_t *arc = &GRAPH_ARCS[surface][i];
            if (arc->ring == HORIZONTAL_RING) {
                continue;
            }
            add_ray(&nodes[arc->start], frame[arc->ring][arc->first]);
            add_ray(&nodes[arc->end], frame[arc->ring][arc->last]);
        }
        for (unsigned node = NODE_YELLOW; node < NODE_COUNT; ++node) {
            const graph_pixel_t center = GRAPH_CENTERS[surface][node];
            if (center.ring != HORIZONTAL_RING) {
                continue;
            }
            // The center bridges the vertical arcs after the rest of the equator goes dark.
            junction_color_t *junction = &nodes[node];
            ws2815_pixel_t *pixel = &frame[center.ring][center.pixel];
            add_ray(junction, *pixel);
            *pixel = junction->strongest;
        }
    }
}

static void render_plane_sweep(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    const float travel = TUNING(PLANE_TRAVEL) * OUTER_RADIUS;
    const unsigned width = lroundf(TUNING(PLANE_HALF_WIDTH) * OUTER_RADIUS);
    const unsigned idle_intensity = lroundf(255 * TUNING(PLANE_IDLE_GLOW));
    const ws2815_pixel_t idle_color = hue_color(TUNING(PLANE_IDLE_HUE), 0.90f);
    if (idle_intensity > 0) {
        add_plane_band(frame, GRAPH_RINGS, lroundf((2.0f * effect.phase - 1.0f) * travel),
                       width, width, idle_color, idle_color, idle_intensity);
    }

    const ws2815_pixel_t white = {255, 255, 255};
    const ws2815_pixel_t edge = hue_color(TUNING(PLANE_EDGE_HUE), 0.90f);
    for (unsigned i = 0; i < PLANE_SHOTS; ++i) {
        const plane_shot_t shot = effect.plane_shots[i];
        if (shot.active) {
            const int height = lroundf((2.0f * shot.progress * shot.progress - 1.0f) * travel);
            const unsigned tail_width = width + lroundf(2.0f * width * shot.progress);
            add_plane_band(frame, GRAPH_RINGS, height, width, tail_width, white, edge, 255);
        }
    }
    keep_plane_equator_junctions(frame);
}

static void start_counter_wave(float strength)
{
    const unsigned node = NODE_YELLOW + random_value() % (NODE_COUNT - NODE_YELLOW);
    const graph_pixel_t center = GRAPH_CENTERS[SURFACE_OUTER][node];
    effect.counter_waves[effect.next_counter_wave] = (counter_wave_t){
        .strength = strength,
        .origin = graph_ring_angle(HORIZONTAL_RING, center.pixel),
    };
    effect.next_counter_wave = (effect.next_counter_wave + 1) % COUNTER_WAVE_PAIRS;
}

static void tick_counter_waves(void)
{
    for (unsigned i = 0; i < COUNTER_WAVE_PAIRS; ++i) {
        counter_wave_t *wave = &effect.counter_waves[i];
        if (wave->strength > 0.0f) {
            const float ticks = wave->progress < 1.0f ? TUNING(COUNTER_APPROACH_TICKS) :
                                                        TUNING(COUNTER_COLLISION_TICKS);
            wave->progress += 1.0f / ticks;
            if (wave->progress >= 2.0f) {
                wave->strength = 0.0f;
            }
        }
    }
    if (every(TUNING(COUNTER_IDLE_INTERVAL))) {
        start_counter_wave(TUNING(COUNTER_IDLE_STRENGTH));
    }
}

static void render_counter_waves(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    const unsigned width = lroundf(TUNING(COUNTER_WAVE_WIDTH) * OUTER_RADIUS);
    const ws2815_pixel_t north = hue_color(TUNING(COUNTER_NORTH_HUE), 0.91f);
    const ws2815_pixel_t south = hue_color(TUNING(COUNTER_SOUTH_HUE), 0.91f);
    const ws2815_pixel_t collision = hue_color(TUNING(COUNTER_COLLISION_HUE), 0.80f);
    const ws2815_pixel_t white = {255, 255, 255};

    for (unsigned i = 0; i < COUNTER_WAVE_PAIRS; ++i) {
        const counter_wave_t *wave = &effect.counter_waves[i];
        if (wave->strength == 0.0f) {
            continue;
        }
        if (wave->progress < 1.0f) {
            const int height = lroundf((1.0f - wave->progress) * OUTER_RADIUS);
            const unsigned intensity = lroundf(255.0f * wave->strength);
            add_plane_band(frame, HORIZONTAL_RING, height, width, width, north, north, intensity);
            add_plane_band(frame, HORIZONTAL_RING, -height, width, width, south, south, intensity);
            continue;
        }

        const float age = wave->progress - 1.0f;
        const float flash = wave->strength * clamp(1.0f - 6.0f * age);
        if (flash > 0.0f) {
            add_plane_band(frame, HORIZONTAL_RING, 0, width, width, white, collision, lroundf(255.0f * flash));
        }
        const float spread = age * 32768.0f;
        for (unsigned pixel = 0; pixel < GRAPH_PIXELS; ++pixel) {
            const uint16_t angle = graph_ring_angle(HORIZONTAL_RING, pixel);
            const uint16_t arc = angle - wave->origin;
            const unsigned distance = arc <= 32768 ? arc : 65536 - arc;
            const float level = (1.0f - age) * wave->strength * glow(distance - spread, 5000.0f);
            light(frame, (graph_pixel_t){HORIZONTAL_RING, pixel}, collision.red * level,
                  collision.green * level, collision.blue * level);
        }
    }
    keep_plane_equator_junctions(frame);
}

static uint8_t next_pencil_route(uint8_t incoming)
{
    const unsigned node = route_end(SURFACE_OUTER, incoming);
    const unsigned ring = route_arc(SURFACE_OUTER, incoming)->ring;
    uint8_t routes[ARC_COUNT];
    const unsigned count = outgoing_routes(SURFACE_OUTER, node, routes);
    const bool turn = random_value() % 65536 < TUNING(PENCIL_TURN_CHANCE) * 65536.0f;
    unsigned matching = 0;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t candidate = routes[i];
        if (candidate != (incoming ^ REVERSE) &&
            (route_arc(SURFACE_OUTER, candidate)->ring != ring) == turn) {
            routes[matching++] = candidate;
        }
    }
    return matching ? routes[random_value() % matching] : incoming ^ REVERSE;
}

static void tick_sound_pencil(uint8_t sound, const uint8_t bands[AUDIO_BANDS])
{
    const unsigned fade = TUNING(PENCIL_FADE_STEP);
    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        for (unsigned pixel = 0; pixel < GRAPH_PIXELS; ++pixel) {
            uint8_t *level = &effect.ink[ring][pixel].level;
            *level = *level > fade ? *level - fade : 0;
        }
    }

    const float gate = TUNING(PENCIL_SOUND_THRESHOLD);
    const float waveform = clamp((sound / 255.0f - gate) / (1.0f - gate));
    const float level = fmaxf(waveform, effect.accent);
    if (level <= 0.08f) {
        return;
    }
    const unsigned total = bands[0] + bands[1] + bands[2];
    const float spectral_balance = total ? (0.5f * bands[1] + bands[2]) / total : 0.5f;
    const float warm = TUNING(PENCIL_WARM_HUE);
    const float hue = warm + (TUNING(PENCIL_COOL_HUE) - warm) * spectral_balance;
    const ws2815_pixel_t color = hue_color(hue, 0.90f);
    const unsigned steps = 1 + lroundf(TUNING(PENCIL_SOUND_STEPS) * level);
    const ink_pixel_t ink = {.color = color, .level = (uint8_t)lroundf(80.0f + 175.0f * level)};
    for (unsigned i = 0; i < steps; ++i) {
        const uint8_t route = effect.pencil_route;
        const unsigned outer = arc_length(route_arc(SURFACE_OUTER, route)) - 1;
        const unsigned inner = arc_length(route_arc(SURFACE_INNER, route)) - 1;
        const unsigned span = outer > inner ? outer : inner;
        const unsigned step = effect.pencil_step++;
        const graph_pixel_t outside = route_pixel(SURFACE_OUTER, route, (step * outer + span / 2) / span);
        const graph_pixel_t inside = route_pixel(SURFACE_INNER, route, (step * inner + span / 2) / span);
        effect.ink[outside.ring][outside.pixel] = ink;
        effect.ink[inside.ring][inside.pixel] = ink;
        if (step == span) {
            effect.pencil_route = next_pencil_route(route);
            effect.pencil_step = 0;
        }
    }
}

static void render_sound_pencil(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    const float glow = TUNING(PENCIL_INK_GLOW) / 255.0f;
    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        for (unsigned pixel = 0; pixel < GRAPH_PIXELS; ++pixel) {
            const ink_pixel_t *ink = &effect.ink[ring][pixel];
            if (ink->level > 0) {
                const float level = ink->level * glow;
                light(frame, (graph_pixel_t){ring, pixel}, ink->color.red * level,
                      ink->color.green * level, ink->color.blue * level);
            }
        }
    }
}

static const float OVERFLOW_LIP_LEVEL = 0.65f;

static unsigned overflow_distance(uint16_t angle)
{
    const uint16_t arc = angle - effect.overflow.origin;
    return arc <= 32768 ? arc : 65536 - arc;
}

static void tick_equator_overflow(uint8_t sound)
{
    overflow_t *water = &effect.overflow;
    effect.phase += 0.045f;
    if (effect.phase >= 6.2831853f) {
        effect.phase -= 6.2831853f;
    }

    const float target = clamp(TUNING(OVERFLOW_SOUND_GAIN) * sound / 255.0f);
    const float response = target > water->level ? TUNING(OVERFLOW_RISE) : TUNING(OVERFLOW_FALL);
    water->level = clamp(water->level + (target - water->level) * response + effect.pending_impact);
    effect.pending_impact = 0.0f;

    if (water->level < OVERFLOW_LIP_LEVEL - 0.10f) {
        water->spill_armed = true;
    }
    if (water->age < 1.0f) {
        water->age += 1.0f / TUNING(OVERFLOW_SPILL_TICKS);
    } else if (water->spill_armed && water->level >= OVERFLOW_LIP_LEVEL) {
        const unsigned node = NODE_YELLOW + random_value() % (NODE_COUNT - NODE_YELLOW);
        const graph_pixel_t center = GRAPH_CENTERS[SURFACE_OUTER][node];
        water->origin = graph_ring_angle(HORIZONTAL_RING, center.pixel);
        water->age = 0.0f;
        water->spill_armed = false;
    }
}

static void render_equator_overflow(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    const overflow_t *water = &effect.overflow;
    const ws2815_pixel_t pool = hue_color(TUNING(OVERFLOW_POOL_HUE), 0.90f);
    const float base = -OUTER_RADIUS * (1.0f - TUNING(OVERFLOW_IDLE_DEPTH));
    const float height = water->level <= OVERFLOW_LIP_LEVEL ?
        base * (1.0f - water->level / OVERFLOW_LIP_LEVEL) :
        OUTER_RADIUS * TUNING(OVERFLOW_PEAK_HEIGHT) *
            (water->level - OVERFLOW_LIP_LEVEL) / (1.0f - OVERFLOW_LIP_LEVEL);
    const float wave_sine = 32.0f * sinf(effect.phase);
    const float wave_cosine = 32.0f * cosf(effect.phase);
    const float intensity = TUNING(OVERFLOW_IDLE_GLOW) + 0.38f * water->level;
    for (unsigned ring = 0; ring < HORIZONTAL_RING; ++ring) {
        const spatial_point_t *points = spatial_ring_points(ring);
        for (unsigned pixel = 0; pixel < GRAPH_PIXELS; ++pixel) {
            const float edge = height + wave_sine * points[pixel].x + wave_cosine * points[pixel].y;
            const float depth = edge - RING_HEIGHTS[ring][pixel];
            const float fill = clamp(depth / 55.0f);
            const float crest = glow(depth - 24.0f, 60.0f);
            const float level = intensity * (0.32f * fill + 0.68f * crest);
            light(frame, (graph_pixel_t){ring, pixel}, pool.red * level, pool.green * level, pool.blue * level);
        }
    }

    const float submerged = clamp(1.0f + (water->level - OVERFLOW_LIP_LEVEL) / 0.06f);
    const float draining = clamp(3.0f * (1.0f - water->age));
    const float equator_fill = intensity * 0.60f * fmaxf(submerged, draining);
    if (equator_fill > 0.0f) {
        for (unsigned pixel = 0; pixel < GRAPH_PIXELS; ++pixel) {
            light(frame, (graph_pixel_t){HORIZONTAL_RING, pixel}, pool.red * equator_fill,
                  pool.green * equator_fill, pool.blue * equator_fill);
        }
    }

    if (water->age < 1.0f) {
        const ws2815_pixel_t spill = hue_color(TUNING(OVERFLOW_SPILL_HUE), 0.76f);
        const float spread = water->age * (32768.0f / 0.48f);
        if (spread < 38000.0f) {
            for (unsigned pixel = 0; pixel < GRAPH_PIXELS; ++pixel) {
                const unsigned distance = overflow_distance(graph_ring_angle(HORIZONTAL_RING, pixel));
                const float level = glow(distance - spread, 5000.0f) * (1.0f - 0.7f * water->age);
                light(frame, (graph_pixel_t){HORIZONTAL_RING, pixel}, spill.red * level,
                      spill.green * level, spill.blue * level);
            }
        }
        for (unsigned i = 0; i < ARC_COUNT; ++i) {
            const graph_arc_t *arc = &GRAPH_ARCS[SURFACE_INNER][i];
            if (arc->start != NODE_BOTTOM && arc->end != NODE_BOTTOM) {
                continue;
            }
            const bool reverse = arc->start == NODE_BOTTOM;
            const unsigned node = reverse ? arc->end : arc->start;
            const graph_pixel_t center = GRAPH_CENTERS[SURFACE_OUTER][node];
            const float arrival = overflow_distance(graph_ring_angle(HORIZONTAL_RING, center.pixel)) *
                                  (0.48f / 32768.0f);
            const float progress = (water->age - arrival) / 0.46f;
            if (progress < 0.0f || progress > 1.15f) {
                continue;
            }
            const unsigned length = arc_length(arc);
            const float head = progress * progress * (length - 1);
            for (unsigned pixel = 0; pixel < length; ++pixel) {
                const float level = glow(pixel - head, TUNING(OVERFLOW_DROP_WIDTH)) * clamp(1.5f - progress);
                light(frame, route_pixel(SURFACE_INNER, i | (reverse ? REVERSE : 0), pixel),
                      spill.red * level, spill.green * level, spill.blue * level);
            }
        }
    }
    keep_plane_equator_junctions(frame);
}

static void start_shadow(float strength)
{
    const float azimuth = (random_value() % 65536) * (6.2831853f / 65536.0f);
    const float elevation = asinf((random_value() % 65536) * (2.0f / 65535.0f) - 1.0f);
    effect.shadows[effect.next_shadow] = (shadow_pulse_t){
        .axis = spotlight_direction(azimuth, elevation),
        .strength = strength,
    };
    effect.next_shadow = (effect.next_shadow + 1) % SHADOW_PULSES;
}

static void tick_flash_shadow(void)
{
    effect.phase += TUNING(SHADOW_BACKGROUND_SPEED);
    if (effect.phase >= 6.2831853f) {
        effect.phase -= 6.2831853f;
    }
    const float lifetime = 1.0f + TUNING(SHADOW_DELAY);
    const float step = 1.0f / TUNING(SHADOW_TRAVEL_TICKS);
    for (unsigned i = 0; i < SHADOW_PULSES; ++i) {
        shadow_pulse_t *pulse = &effect.shadows[i];
        if (pulse->strength > 0.0f) {
            pulse->age += step;
            if (pulse->age >= lifetime) {
                pulse->strength = 0.0f;
            }
        }
    }
}

typedef struct {
    float center, inner_scale, outer_scale, strength;
} shadow_band_t;

static shadow_band_t shadow_band(float progress, float width, float strength)
{
    const float angle = clamp(progress) * 3.1415927f;
    const float center = cosf(angle);
    const float inner = cosf(fmaxf(0.0f, angle - width));
    const float outer = cosf(fminf(3.1415927f, angle + width));
    return (shadow_band_t){
        .center = center,
        .inner_scale = 1.0f / fmaxf(0.0001f, inner - center),
        .outer_scale = 1.0f / fmaxf(0.0001f, center - outer),
        .strength = strength,
    };
}

static float shadow_band_glow(shadow_band_t band, float projection)
{
    const float offset = projection - band.center;
    const float edge = offset >= 0.0f ? offset * band.inner_scale : -offset * band.outer_scale;
    const float level = clamp(1.0f - edge);
    return band.strength * level * level;
}

static void render_flash_shadow(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    const spatial_point_t background = spotlight_direction(effect.phase, 0.34f);
    const ws2815_pixel_t color = hue_color(TUNING(SHADOW_BACKGROUND_HUE), 0.80f);
    const float glow = TUNING(SHADOW_BACKGROUND_GLOW);
    const float delay = TUNING(SHADOW_DELAY);
    const float width = TUNING(SHADOW_WIDTH);
    const float depth = TUNING(SHADOW_DEPTH);
    const float flash_gain = TUNING(SHADOW_FLASH_GAIN);
    shadow_band_t flashes[SHADOW_PULSES] = {0};
    shadow_band_t shadows[SHADOW_PULSES] = {0};
    for (unsigned i = 0; i < SHADOW_PULSES; ++i) {
        const shadow_pulse_t *pulse = &effect.shadows[i];
        if (pulse->strength <= 0.0f) {
            continue;
        }
        if (pulse->age < 1.0f) {
            const float fading = 1.0f - pulse->age;
            flashes[i] = shadow_band(pulse->age, 0.65f * width, flash_gain * pulse->strength * fading * fading);
        }
        if (pulse->age >= delay) {
            const float travel = pulse->age - delay;
            shadows[i] = shadow_band(travel, width, depth * pulse->strength * clamp((1.0f - travel) * 4.0f));
        }
    }

    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        const spatial_point_t *points = spatial_ring_points(ring);
        for (unsigned pixel = 0; pixel < GRAPH_PIXELS; ++pixel) {
            const spatial_point_t point = points[pixel];
            float shade = 0.0f;
            float flash = 0.0f;
            for (unsigned i = 0; i < SHADOW_PULSES; ++i) {
                if (flashes[i].strength > 0.0f || shadows[i].strength > 0.0f) {
                    const float projection = spotlight_dot(effect.shadows[i].axis, point);
                    shade = fmaxf(shade, shadow_band_glow(shadows[i], projection));
                    flash = fmaxf(flash, shadow_band_glow(flashes[i], projection));
                }
            }
            const float sweep = 0.5f + 0.5f * spotlight_dot(background, point);
            const float light_level = glow * (0.28f + 0.72f * sweep * sweep) * (1.0f - clamp(shade));
            light(frame, (graph_pixel_t){ring, pixel}, color.red * light_level + 240.0f * flash,
                  color.green * light_level + 220.0f * flash, color.blue * light_level + 190.0f * flash);
        }
    }
}

static void choose_spiral_route(unsigned spiral)
{
    uint8_t *routes = effect.spiral_routes[spiral];
    const uint8_t previous = routes[1] & ~REVERSE;
    const uint8_t other = effect.spiral_routes[1 - spiral][1] & ~REVERSE;
    uint8_t candidates[ARC_COUNT];
    unsigned count = 0;
    for (unsigned i = 0; i < ARC_COUNT; ++i) {
        const graph_arc_t *arc = &GRAPH_ARCS[SURFACE_OUTER][i];
        if (arc->ring == HORIZONTAL_RING && i != previous && i != other) {
            candidates[count++] = i;
        }
    }

    const uint8_t horizontal = candidates[random_value() % count];
    const graph_arc_t *arc = &GRAPH_ARCS[SURFACE_OUTER][horizontal];
    const bool reverse = random_value() & 1U;
    const unsigned entry = reverse ? arc->end : arc->start;
    const unsigned exit = reverse ? arc->start : arc->end;
    routes[0] = route_between(NODE_BOTTOM, entry);
    routes[1] = horizontal | (reverse ? REVERSE : 0);
    routes[2] = route_between(exit, NODE_TOP);
}

static void tick_double_spiral(void)
{
    const float drive = fmaxf(effect.sound, effect.accent);
    const float previous = effect.phase;
    effect.phase += TUNING(SPIRAL_IDLE_STEP) + TUNING(SPIRAL_SOUND_STEP) * drive;
    if (previous < 0.5f && effect.phase >= 0.5f) {
        choose_spiral_route(1);
    }
    if (effect.phase >= 1.0f) {
        effect.phase -= 1.0f;
        choose_spiral_route(0);
    }
}

static void render_double_spiral(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    const float drive = fmaxf(effect.sound, effect.accent);
    const float head_width = TUNING(SPIRAL_HEAD_WIDTH);
    const float idle_trail = TUNING(SPIRAL_IDLE_TRAIL);
    const float extra_trail = TUNING(SPIRAL_SOUND_TRAIL);
    const float trail = idle_trail + extra_trail * drive;
    const float intensity = TUNING(SPIRAL_IDLE_GLOW) + TUNING(SPIRAL_SOUND_GLOW) * drive;
    const float hues[SPIRAL_COUNT] = {TUNING(SPIRAL_FIRST_HUE), TUNING(SPIRAL_SECOND_HUE)};
    uint8_t mask[GRAPH_RINGS][GRAPH_PIXELS];

    for (unsigned spiral = 0; spiral < SPIRAL_COUNT; ++spiral) {
        const uint8_t *routes = effect.spiral_routes[spiral];
        const unsigned total = route_span(routes[0]) + route_span(routes[1]) + route_span(routes[2]);
        const float phase = effect.phase + 0.5f * spiral;
        const float span_with_tail = total + idle_trail + extra_trail + head_width;
        float position = (phase >= 1.0f ? phase - 1.0f : phase) * span_with_tail - head_width;
        memset(mask, 0, sizeof(mask));
        for (unsigned leg = 0; leg < SPIRAL_LEGS; ++leg) {
            const unsigned surface = (spiral + leg) % SURFACE_COUNT;
            const uint8_t route = routes[leg];
            const unsigned span = route_span(route);
            const graph_arc_t *arc = route_arc(surface, route);
            const unsigned length = arc_length(arc);
            const unsigned start = route & REVERSE ? arc->end : arc->start;
            const unsigned end = route_end(surface, route);
            mark_route_light(mask, GRAPH_CENTERS[surface][start], route_light_profile(position, head_width, trail));
            mark_route_light(mask, GRAPH_CENTERS[surface][end], route_light_profile(position - span, head_width, trail));
            for (unsigned step = 0; step < length; ++step) {
                const float offset = (step + 1) * (float)span / (length + 1);
                mark_route_light(mask, route_pixel(surface, route, step),
                                 route_light_profile(position - offset, head_width, trail));
            }
            position -= span;
        }
        const ws2815_pixel_t color = hue_color(hues[spiral], 0.90f);
        for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
            for (unsigned pixel = 0; pixel < GRAPH_PIXELS; ++pixel) {
                if (mask[ring][pixel] > 0) {
                    const float level = mask[ring][pixel] * (intensity / 255.0f);
                    light(frame, (graph_pixel_t){ring, pixel}, color.red * level,
                          color.green * level, color.blue * level);
                }
            }
        }
    }
}

static void reset_tuning_fork(void)
{
    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        const unsigned mode = ring + 2;
        for (unsigned pixel = 0; pixel < GRAPH_PIXELS; ++pixel) {
            const float angle = graph_ring_angle(ring, pixel) * (6.2831853f / 65536.0f);
            effect.fork_shape[ring][pixel] = (int8_t)lroundf(127.0f * cosf(mode * angle));
        }
    }
}

static void tick_tuning_fork(const uint8_t bands[AUDIO_BANDS])
{
    const float gate = TUNING(FORK_BAND_GATE);
    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        spectral_ring_t *state = &effect.spectral_rings[ring];
        const float input = clamp((bands[ring] / 255.0f - gate) * TUNING(FORK_BAND_GAIN));
        const float drive = fmaxf(input, TUNING(FORK_ACCENT_GAIN) * effect.accent);
        const float response = drive > state->level ? TUNING(FORK_ATTACK) : TUNING(FORK_RELEASE);
        state->level += (drive - state->level) * response;
        state->phase += TUNING(FORK_IDLE_STEP) * (1.0f + 0.25f * ring) +
                        TUNING(FORK_SOUND_STEP) * state->level;
        if (state->phase >= 6.2831853f) {
            state->phase -= 6.2831853f;
        }
    }
}

static void render_tuning_fork(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    const float hues[GRAPH_RINGS] = {TUNING(FORK_BASS_HUE), TUNING(FORK_MID_HUE), TUNING(FORK_TREBLE_HUE)};
    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        const spectral_ring_t *state = &effect.spectral_rings[ring];
        const ws2815_pixel_t color = hue_color(hues[ring], 0.93f);
        const float energy = TUNING(FORK_IDLE_GLOW) + TUNING(FORK_SOUND_GLOW) * state->level;
        const float vibration = cosf(state->phase);
        for (unsigned pixel = 0; pixel < GRAPH_PIXELS; ++pixel) {
            const float shape = effect.fork_shape[ring][pixel] * (1.0f / 127.0f);
            const float amplitude = fabsf(shape);
            const float crest = 0.50f + 0.50f * (shape >= 0.0f ? vibration : -vibration);
            const float level = energy * amplitude * amplitude * (0.12f + 0.88f * crest * crest);
            light(frame, (graph_pixel_t){ring, pixel}, color.red * level,
                  color.green * level, color.blue * level);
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
    } else if (kind == GRAPH_LIGHTNING) {
        start_lightning(TUNING(LIGHTNING_IDLE_STRENGTH));
    } else if (kind == GRAPH_COUNTER_WAVES) {
        start_counter_wave(TUNING(COUNTER_IDLE_STRENGTH));
    } else if (kind == GRAPH_SOUND_PENCIL) {
        effect.pencil_route = random_value() % ARC_COUNT | ((random_value() & 1U) ? REVERSE : 0);
    } else if (kind == GRAPH_EQUATOR_OVERFLOW) {
        effect.overflow.age = 1.0f;
        effect.overflow.spill_armed = true;
    } else if (kind == GRAPH_DOUBLE_SPIRAL) {
        choose_spiral_route(0);
        choose_spiral_route(1);
    } else if (kind == GRAPH_TUNING_FORK) {
        reset_tuning_fork();
    } else if (kind == GRAPH_WEAVE) {
        reset_weave();
    } else if (kind == GRAPH_SPOTLIGHT) {
        effect.spotlight.axis = (spatial_point_t){1.0f, 0.0f, 0.0f};
        effect.spotlight.target = spotlight_target(effect.spotlight.axis);
    } else if (kind == GRAPH_CONSTELLATIONS) {
        reset_stars(esp_timer_get_time());
        add_constellation();
    } else if (kind == GRAPH_PENDULUM) {
        reset_pendulum();
    } else if (kind == GRAPH_EQUATOR) {
        effect.equator.rotation = -TUNING(EQUATOR_QUIET_ROTATION);
    }
}

void graph_effect_accent(uint8_t strength)
{
    effect.accent = fmaxf(effect.accent, 0.55f + 0.45f * clamp(strength / 64.0f));
    switch (effect.kind) {
    case GRAPH_ECHO:
        start_echo(effect.accent);
        break;
    case GRAPH_LIGHTNING:
        start_lightning(effect.accent);
        break;
    case GRAPH_COUNTER_WAVES:
        start_counter_wave(effect.accent);
        break;
    case GRAPH_SOUND_PENCIL:
        break;
    case GRAPH_EQUATOR_OVERFLOW:
        effect.pending_impact = fmaxf(effect.pending_impact,
            TUNING(OVERFLOW_IMPULSE) * clamp(strength / 64.0f));
        break;
    case GRAPH_FLASH_SHADOW:
        start_shadow(effect.accent);
        break;
    case GRAPH_DOUBLE_SPIRAL:
    case GRAPH_TUNING_FORK:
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
    case GRAPH_SPOTLIGHT:
        effect.spotlight.impulse = fmaxf(effect.spotlight.impulse, strength / 64.0f);
        break;
    case GRAPH_COMPASS:
        break;
    case GRAPH_WEAVE:
        for (unsigned i = 0; i < (unsigned)TUNING(WEAVE_THREAD_COUNT); ++i) {
            effect.threads[i].turn_at_node = true;
        }
        break;
    case GRAPH_CONSTELLATIONS:
        add_constellation();
        start_asteroid(clamp(strength / 64.0f));
        break;
    case GRAPH_IMPRINT:
        effect.pending_impact = effect.accent;
        break;
    case GRAPH_PENDULUM:
        pendulum_accent(strength);
        break;
    case GRAPH_EQUATOR:
        effect.equator.impulse = fmaxf(effect.equator.impulse, strength / 64.0f);
        break;
    case GRAPH_SPECTRAL_RINGS:
        break;
    case GRAPH_PLANE_SWEEP:
        effect.plane_shots[effect.next_plane_shot] = (plane_shot_t){.active = true};
        effect.next_plane_shot = (effect.next_plane_shot + 1) % PLANE_SHOTS;
        break;
    }
}

void graph_effect_tick(uint8_t sound, const uint8_t bands[AUDIO_BANDS], uint8_t idle_speed, uint8_t sound_speed,
                       float frame_ticks)
{
    ++effect.frame;
    effect.sound += (sound / 255.0f - effect.sound) * 0.095f;
    effect.accent *= effect.kind == GRAPH_CONSTELLATIONS ? TUNING(STARS_FLASH_HOLD) : 0.90f;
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
    case GRAPH_SPOTLIGHT:
        tick_spotlight(sound);
        break;
    case GRAPH_CONSTELLATIONS:
        tick_constellations(sound);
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
    case GRAPH_EQUATOR:
        tick_equator(sound);
        break;
    case GRAPH_SPECTRAL_RINGS:
        tick_spectral_rings(bands, idle_speed, sound_speed, frame_ticks);
        break;
    case GRAPH_PLANE_SWEEP:
        tick_plane_sweep(idle_speed, sound_speed, frame_ticks);
        break;
    case GRAPH_LIGHTNING:
        tick_lightning();
        break;
    case GRAPH_COUNTER_WAVES:
        tick_counter_waves();
        break;
    case GRAPH_SOUND_PENCIL:
        tick_sound_pencil(sound, bands);
        break;
    case GRAPH_EQUATOR_OVERFLOW:
        tick_equator_overflow(sound);
        break;
    case GRAPH_FLASH_SHADOW:
        tick_flash_shadow();
        break;
    case GRAPH_DOUBLE_SPIRAL:
        tick_double_spiral();
        break;
    case GRAPH_TUNING_FORK:
        tick_tuning_fork(bands);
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
    case GRAPH_SPOTLIGHT: render_spotlight(frame); break;
    case GRAPH_CONSTELLATIONS:
        render_constellations(frame);
        graph_join_frame(frame, false);
        render_asteroids(frame);
        break;
    case GRAPH_COMPASS: render_compass(frame); break;
    case GRAPH_IMPRINT: render_imprint(frame); break;
    case GRAPH_PENDULUM: render_pendulum(frame); break;
    case GRAPH_EQUATOR: render_equator(frame); break;
    case GRAPH_SPECTRAL_RINGS: render_spectral_rings(frame); break;
    case GRAPH_PLANE_SWEEP: render_plane_sweep(frame); break;
    case GRAPH_LIGHTNING: render_lightning(frame); break;
    case GRAPH_COUNTER_WAVES: render_counter_waves(frame); break;
    case GRAPH_SOUND_PENCIL: render_sound_pencil(frame); break;
    case GRAPH_EQUATOR_OVERFLOW: render_equator_overflow(frame); break;
    case GRAPH_FLASH_SHADOW: render_flash_shadow(frame); break;
    case GRAPH_DOUBLE_SPIRAL: render_double_spiral(frame); break;
    case GRAPH_TUNING_FORK: render_tuning_fork(frame); break;
    }
}
