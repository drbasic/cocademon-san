#include "graph_effect.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "ring_angles.h"
#include "ring_heights.h"

typedef struct {
    uint8_t start, end, ring, first, last, continuation;
} graph_arc_t;

typedef struct {
    uint8_t ring, pixel;
} graph_pixel_t;

#include "ring_topology_data.h"

enum { ECHO_COUNT = 3, SPARK_COUNT = 8, REVERSE = 0x80, NO_DISTANCE = 1000 };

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
    return 1 + abs((int)arc->last - arc->first) + (arc->continuation != UINT8_MAX);
}

static graph_pixel_t arc_pixel(const graph_arc_t *arc, unsigned offset)
{
    const unsigned interval = 1 + abs((int)arc->last - arc->first);
    if (offset == interval) {
        return (graph_pixel_t){arc->ring, arc->continuation};
    }
    const int step = arc->last < arc->first ? -1 : 1;
    return (graph_pixel_t){arc->ring, arc->first + step * (int)offset};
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
            const unsigned arrival = echo->distance[node] + arc_length(arc);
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
                const unsigned forward = start + k;
                const unsigned backward = end + length - 1 - k;
                const unsigned distance = forward < backward ? forward : backward;
                const float level = echo_intensity(echo, distance);
                const float white = 1.0f / (1.0f + distance * 0.050f);
                light(frame, arc_pixel(arc, k), 125.0f * level * white,
                      (16.0f + 110.0f * white) * level, 141.0f * level);
            }
        }
        if (echo->surface == SURFACE_OUTER) {
            for (unsigned node = 0; node < NODE_COUNT; ++node) {
                const float level = echo_intensity(echo, echo->distance[node]);
                light(frame, GRAPH_SHARED[node], 88.0f * level, 100.0f * level, 127.0f * level);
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
    const float meeting = 0.48f * (effect.sound - 0.34f);
    const float progress = fminf(1.0f, effect.phase / 0.69f);
    const float top = 1.12f + (meeting - 1.12f) * progress;
    const float bottom = -1.12f + (meeting + 1.12f) * progress;
    for (unsigned ring = 0; ring < GRAPH_RINGS; ++ring) {
        for (unsigned pixel = 0; pixel < GRAPH_PIXELS; ++pixel) {
            const graph_pixel_t p = {ring, pixel};
            const float height = RING_HEIGHTS[ring][pixel] / (float)OUTER_RADIUS;
            if (effect.phase < 0.77f) {
                const float width = 0.24f + 0.14f * effect.sound;
                const float fade = clamp((0.77f - effect.phase) / 0.10f);
                const float cyan = glow(height - top, width) * fade;
                const float amber = glow(height - bottom, width) * fade;
                light(frame, p, 6.0f * cyan + 115.0f * amber,
                      88.0f * cyan + 51.0f * amber, 132.0f * cyan + 5.0f * amber);
            }
            if (effect.phase >= 0.69f && ring == 2) {
                const float azimuth = (RING_ANGLES[ring][pixel] & 0x7fff) / 32768.0f;
                const float spread = fminf(azimuth, 1.0f - azimuth);
                const float age = (effect.phase - 0.69f) / 0.31f;
                const float wave = glow(spread - age * 0.62f, 0.17f) * (1.0f - age);
                light(frame, p, 102.0f * wave, 64.0f * wave, 132.0f * wave);
            }
        }
    }
}

static void render_breath(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS])
{
    for (unsigned surface = 0; surface < SURFACE_COUNT; ++surface) {
        bool drawn[GRAPH_RINGS][GRAPH_PIXELS] = {0};
        const float body = surface == SURFACE_OUTER ? effect.fill : 1.0f - effect.fill;
        for (unsigned a = 0; a < ARC_COUNT; ++a) {
            const graph_arc_t *arc = &GRAPH_ARCS[surface][a];
            for (unsigned k = 0; k < arc_length(arc); ++k) {
                const graph_pixel_t p = arc_pixel(arc, k);
                if (drawn[p.ring][p.pixel]) {
                    continue;
                }
                drawn[p.ring][p.pixel] = true;
                const float height = RING_HEIGHTS[p.ring][p.pixel] / (float)OUTER_RADIUS;
                const float ripple = glow(height + 1.0f - effect.phase, 0.27f) * effect.accent;
                const float level = 0.12f + body * (0.45f + 0.18f * height);
                const float warm = surface == SURFACE_OUTER ? 1.0f : 0.25f;
                light(frame, p, 24.0f * level * warm + 30.0f * ripple,
                      19.0f * level + 39.0f * ripple, 39.0f * level + 45.0f * ripple);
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

void graph_effect_reset(graph_effect_kind_t kind, uint32_t seed)
{
    memset(&effect, 0, sizeof(effect));
    effect.kind = kind;
    effect.random = seed ? seed : 1;
    if (kind == GRAPH_ECHO) {
        start_echo(0.55f);
    } else if (kind == GRAPH_SPARKS) {
        start_spark();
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
        break;
    }
}

void graph_effect_tick(uint8_t sound)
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
    case GRAPH_POLES:
        effect.phase += 0.017f + 0.016f * effect.sound + 0.015f * effect.accent;
        if (effect.phase >= 1.0f) {
            effect.phase -= 1.0f;
        }
        break;
    case GRAPH_BREATH:
        effect.fill += (effect.sound - effect.fill) * (effect.sound > effect.fill ? 0.063f : 0.026f);
        effect.phase += 0.13f;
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
    }
}
