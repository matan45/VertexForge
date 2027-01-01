#include "CutFace.hpp"
#include "CutFaceGrid.hpp"
#include <glm/geometric.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <numbers>
#include <unordered_map>
#include <utility>

namespace destruction
{
    namespace
    {
        constexpr uint32_t none = UINT32_MAX;

        using Points = std::vector<glm::dvec2>;
        using Ring = std::vector<uint32_t>; // corners in order, the last one followed by the first

        double cross(const glm::dvec2& a, const glm::dvec2& b) { return a.x * b.y - a.y * b.x; }

        // Twice the area of abc, positive when it is counterclockwise.
        double turn(const glm::dvec2& a, const glm::dvec2& b, const glm::dvec2& c) { return cross(b - a, c - a); }

        double signedArea(const Points& corners, const Ring& ring)
        {
            double doubled = 0.0;
            for (size_t i = 0; i < ring.size(); ++i)
                doubled += cross(corners[ring[i]], corners[ring[(i + 1) % ring.size()]]);
            return doubled * 0.5;
        }

        double lengthOf(const Points& corners, const Ring& ring)
        {
            double length = 0.0;
            for (size_t i = 0; i < ring.size(); ++i)
                length += glm::distance(corners[ring[i]], corners[ring[(i + 1) % ring.size()]]);
            return length;
        }

        void weldCorners(std::span<const glm::dvec2> points, double weldDistance, CutFace& face)
        {
            // Cells as large as the weld distance. Only ever looked up, so its order changes nothing.
            std::unordered_map<uint64_t, std::vector<uint32_t>> grid;
            const auto cellOf = [&](double value, double origin)
            {
                return static_cast<int64_t>(std::floor((value - origin) / weldDistance));
            };
            const auto keyOf = [](int64_t x, int64_t y)
            {
                return static_cast<uint64_t>(x) * 73856093ull ^ static_cast<uint64_t>(y) * 19349663ull;
            };
            const auto nearest = [&](const glm::dvec2& point)
            {
                const int64_t x = cellOf(point.x, points.front().x);
                const int64_t y = cellOf(point.y, points.front().y);
                uint32_t best = none;
                double bestDistance = weldDistance;
                for (int64_t dy = -1; dy <= 1; ++dy)
                {
                    for (int64_t dx = -1; dx <= 1; ++dx)
                    {
                        const auto cell = grid.find(keyOf(x + dx, y + dy));
                        if (cell == grid.end()) continue;
                        for (const uint32_t corner : cell->second)
                        {
                            const double distance = glm::distance(point, points[face.corners[corner]]);
                            if (distance < bestDistance || (distance == bestDistance && corner < best))
                            {
                                best = corner;
                                bestDistance = distance;
                            }
                        }
                    }
                }
                return best;
            };

            for (uint32_t i = 0; i < static_cast<uint32_t>(points.size()); ++i)
            {
                if (nearest(points[i]) != none) continue;
                const uint64_t key = keyOf(cellOf(points[i].x, points.front().x), cellOf(points[i].y, points.front().y));
                grid[key].push_back(static_cast<uint32_t>(face.corners.size()));
                face.corners.push_back(i);
            }
            // Assigned once all corners are known: two points in the same place always get the same one.
            face.cornerOf.reserve(points.size());
            for (const glm::dvec2& point : points)
                face.cornerOf.push_back(nearest(point));
        }

        // Follows the edges from corner to corner and splits them into rings that pass each corner once.
        class EdgeWalker
        {
        public:
            struct Trace
            {
                Ring ring;
                bool closed;
            };

            EdgeWalker(const Points& corners, const std::vector<uint32_t>& cornerOf)
                : corners(corners), next(corners.size()), onPath(corners.size(), none)
            {
                for (size_t i = 0; i + 1 < cornerOf.size(); i += 2)
                {
                    const uint32_t from = cornerOf[i];
                    const uint32_t to = cornerOf[i + 1];
                    if (from == to) continue;
                    // An edge that runs both ways has material on both sides, or is a sheet without thickness.
                    const auto back = std::ranges::find(next[to], from);
                    if (back != next[to].end())
                        next[to].erase(back);
                    else
                        next[from].push_back(to);
                }
            }

            std::vector<Trace> walk()
            {
                std::vector<int64_t> starts(corners.size(), 0);
                for (uint32_t corner = 0; corner < static_cast<uint32_t>(next.size()); ++corner)
                {
                    starts[corner] += static_cast<int64_t>(next[corner].size());
                    for (const uint32_t to : next[corner])
                        --starts[to];
                }
                // The chains of an open mesh first: what they leave are closed outlines.
                for (uint32_t corner = 0; corner < static_cast<uint32_t>(next.size()); ++corner)
                    for (int64_t i = 0; i < starts[corner]; ++i)
                        follow(corner);
                for (uint32_t corner = 0; corner < static_cast<uint32_t>(next.size()); ++corner)
                    while (!next[corner].empty())
                        follow(corner);
                return std::move(traces);
            }

        private:
            void follow(uint32_t start)
            {
                Ring path{start};
                onPath[start] = 0;
                for (uint32_t to = takeNext(path); to != none; to = takeNext(path))
                {
                    if (onPath[to] == none)
                    {
                        onPath[to] = static_cast<uint32_t>(path.size());
                        path.push_back(to);
                        continue;
                    }
                    const auto first = path.begin() + onPath[to];
                    traces.push_back({Ring(first, path.end()), true});
                    for (auto it = first + 1; it != path.end(); ++it)
                        onPath[*it] = none;
                    path.erase(first + 1, path.end());
                }
                for (const uint32_t corner : path)
                    onPath[corner] = none;
                if (path.size() >= 3)
                    traces.push_back({std::move(path), false});
            }

            // The sharpest left turn, so that areas which touch in one corner stay apart.
            uint32_t takeNext(const Ring& path)
            {
                Ring& choices = next[path.back()];
                if (choices.empty()) return none;
                size_t best = 0;
                if (choices.size() > 1 && path.size() > 1)
                {
                    const glm::dvec2 at = corners[path.back()];
                    const glm::dvec2 back = corners[path[path.size() - 2]] - at;
                    double bestAngle = 4.0 * std::numbers::pi;
                    for (size_t i = 0; i < choices.size(); ++i)
                    {
                        const glm::dvec2 ahead = corners[choices[i]] - at;
                        double angle = std::atan2(cross(ahead, back), glm::dot(ahead, back)); // clockwise from back
                        if (angle <= 0.0) angle += 2.0 * std::numbers::pi;
                        if (angle < bestAngle)
                        {
                            bestAngle = angle;
                            best = i;
                        }
                    }
                }
                const uint32_t to = choices[best];
                choices.erase(choices.begin() + static_cast<ptrdiff_t>(best));
                return to;
            }

            const Points& corners;
            std::vector<Ring> next;       // per corner, where its edges lead that are not used yet
            std::vector<uint32_t> onPath; // per corner, its place on the current path
            std::vector<Trace> traces;
        };

        struct Box
        {
            glm::dvec2 low{std::numeric_limits<double>::infinity()};
            glm::dvec2 high{-std::numeric_limits<double>::infinity()};

            void add(const glm::dvec2& point)
            {
                low = glm::min(low, point);
                high = glm::max(high, point);
            }

            bool holds(const glm::dvec2& point) const
            {
                return point.x >= low.x && point.x <= high.x && point.y >= low.y && point.y <= high.y;
            }
        };

        Box boxOf(const Points& corners, const Ring& ring)
        {
            Box box;
            for (const uint32_t corner : ring)
                box.add(corners[corner]);
            return box;
        }

        Points pointsOf(const Points& corners, const Ring& outline, std::span<const Ring> holes = {})
        {
            Points points;
            for (const uint32_t corner : outline)
                points.push_back(corners[corner]);
            for (const Ring& hole : holes)
                for (const uint32_t corner : hole)
                    points.push_back(corners[corner]);
            return points;
        }

        bool contains(const Points& corners, const Ring& outline, const Box& box, const Ring& hole)
        {
            for (const uint32_t corner : hole)
            {
                if (!box.holds(corners[corner])) return false;
                if (std::ranges::find(outline, corner) != outline.end()) continue; // they touch here
                const glm::dvec2 point = corners[corner];
                bool inside = false;
                for (size_t i = 0; i < outline.size(); ++i)
                {
                    const glm::dvec2 a = corners[outline[i]];
                    const glm::dvec2 b = corners[outline[(i + 1) % outline.size()]];
                    if ((a.y > point.y) != (b.y > point.y) &&
                        point.x < a.x + (b.x - a.x) * (point.y - a.y) / (b.y - a.y))
                        inside = !inside;
                }
                return inside;
            }
            return false;
        }

        size_t rightmost(const Points& corners, const Ring& ring)
        {
            size_t best = 0;
            for (size_t i = 1; i < ring.size(); ++i)
                if (corners[ring[i]].x > corners[ring[best]].x) best = i;
            return best;
        }

        // Makes holes a part of their outline, each by a cut that runs there and back between one corner of each. They
        // must come rightmost first: the ones that wait then never hide the whole outline from the next one.
        class HoleJoiner
        {
        public:
            // `nodeAt` is none for every corner, before and after: one vector serves every area of a cut.
            HoleJoiner(const Points& corners, const Ring& outline, std::span<const Ring> holes, double weldDistance,
                       std::vector<uint32_t>& nodeAt)
                : corners(corners), weldDistance(weldDistance), nodeAt(nodeAt)
                , edges(pointsOf(corners, outline, holes)), outlineNodes(edges)
            {
                uint32_t last = none;
                for (const uint32_t corner : outline)
                    last = insertAfter(last, corner);
                addEdges(outline);
                nextHoleEdge = ends.size();
                for (const Ring& hole : holes)
                    addEdges(hole);
            }

            ~HoleJoiner()
            {
                for (const Node& node : nodes)
                    nodeAt[node.corner] = none;
            }

            HoleJoiner(const HoleJoiner&) = delete;
            HoleJoiner& operator=(const HoleJoiner&) = delete;

            // False when no corner of the outline sees the hole. The holes must come in the order of the constructor.
            bool join(const Ring& hole)
            {
                const size_t firstEdge = nextHoleEdge;
                nextHoleEdge += hole.size();
                size_t from = 0;
                uint32_t at = none;
                for (size_t i = 0; i < hole.size() && at == none; ++i)
                {
                    from = i;
                    at = touching(hole, i);
                }
                const bool touches = at != none;
                if (!touches)
                {
                    from = rightmost(corners, hole);
                    at = nearestInSight(hole[from]);
                    if (at == none)
                    {
                        // It is filled on its own, so it must not hide the outline from the holes behind it.
                        std::fill_n(ends.begin() + static_cast<ptrdiff_t>(firstEdge), hole.size(), std::pair{none, none});
                        return false;
                    }
                    addEdge(hole[from], nodes[at].corner);
                }

                uint32_t last = at;
                for (size_t i = touches ? 1 : 0; i <= hole.size(); ++i)
                    last = insertAfter(last, hole[(from + i) % hole.size()]);
                if (!touches) insertAfter(last, nodes[at].corner);
                return true;
            }

            Ring outline() const
            {
                Ring ring;
                ring.reserve(nodes.size());
                uint32_t node = 0;
                do
                {
                    ring.push_back(nodes[node].corner);
                    node = nodes[node].next;
                } while (node != 0);
                return ring;
            }

        private:
            struct Node
            {
                uint32_t corner;
                uint32_t previous;
                uint32_t next;
                uint32_t sameCorner; // the node that was the last one in this corner before
            };

            uint32_t insertAfter(uint32_t node, uint32_t corner)
            {
                const auto added = static_cast<uint32_t>(nodes.size());
                const uint32_t next = node == none ? added : nodes[node].next;
                nodes.push_back({corner, node == none ? added : node, next, nodeAt[corner]});
                nodes[nodes[added].previous].next = added;
                nodes[next].previous = added;
                nodeAt[corner] = added;
                outlineNodes.add(added, corners[corner]);
                return added;
            }

            void addEdge(uint32_t from, uint32_t to)
            {
                edges.add(static_cast<uint32_t>(ends.size()), corners[from], corners[to], weldDistance);
                ends.emplace_back(from, to);
            }

            void addEdges(const Ring& ring)
            {
                for (size_t i = 0; i < ring.size(); ++i)
                    addEdge(ring[i], ring[(i + 1) % ring.size()]);
            }

            // Whether the area inside the outline begins in the direction of `target` at this node.
            bool opensTowards(uint32_t node, uint32_t target) const
            {
                const glm::dvec2 before = corners[nodes[nodes[node].previous].corner];
                const glm::dvec2 at = corners[nodes[node].corner];
                const glm::dvec2 after = corners[nodes[nodes[node].next].corner];
                const glm::dvec2 point = corners[target];
                if (turn(before, at, after) > 0.0)
                    return turn(at, after, point) > 0.0 && turn(at, point, before) > 0.0;
                return !(turn(at, before, point) >= 0.0 && turn(at, point, after) >= 0.0);
            }

            // The node of the outline in this corner of the hole, or none. A corner that several cuts lead to has
            // several: the hole lies between the edges of one of them.
            uint32_t touching(const Ring& hole, size_t index) const
            {
                const uint32_t first = nodeAt[hole[index]];
                for (uint32_t node = first; node != none; node = nodes[node].sameCorner)
                    if (opensTowards(node, hole[(index + 1) % hole.size()])) return node;
                return first;
            }

            // Whether the straight line between two corners meets no other corner and no edge in between.
            bool isClear(uint32_t from, uint32_t to) const
            {
                const glm::dvec2 start = corners[from];
                const glm::dvec2 end = corners[to];
                const glm::dvec2 line = end - start;
                return !edges.any(std::array{start, end}, weldDistance, [&](uint32_t edge)
                {
                    const auto [a, b] = ends[edge];
                    if (a == none || a == from || a == to) return false;
                    const double along = glm::clamp(glm::dot(corners[a] - start, line) / glm::dot(line, line), 0.0, 1.0);
                    if (glm::distance(corners[a], start + line * along) <= weldDistance) return true;
                    if (b == from || b == to) return false;
                    return turn(start, end, corners[a]) * turn(start, end, corners[b]) < 0.0 &&
                        turn(corners[a], corners[b], start) * turn(corners[a], corners[b], end) < 0.0;
                });
            }

            uint32_t nearestInSight(uint32_t from) const
            {
                using Candidate = std::pair<double, uint32_t>; // distance, node
                std::vector<Candidate> open; // a heap, the nearest first
                uint32_t found = none;
                outlineNodes.visitAround(corners[from],
                    [&](uint32_t node)
                    {
                        open.emplace_back(glm::distance(corners[nodes[node].corner], corners[from]), node);
                        std::ranges::push_heap(open, std::greater{});
                    },
                    [&](double radius)
                    {
                        while (!open.empty() && open.front().first < radius)
                        {
                            const uint32_t nearest = open.front().second;
                            if (opensTowards(nearest, from) && isClear(from, nodes[nearest].corner))
                            {
                                found = nearest;
                                return true;
                            }
                            std::ranges::pop_heap(open, std::greater{});
                            open.pop_back();
                        }
                        return false;
                    });
                return found;
            }

            const Points& corners;
            const double weldDistance;
            std::vector<Node> nodes;       // the outline, from node 0 on
            std::vector<uint32_t>& nodeAt; // per corner, the last node in it
            std::vector<std::pair<uint32_t, uint32_t>> ends; // per edge; none for a hole that was given up
            size_t nextHoleEdge = 0;       // of the hole that join() gets next
            CutFaceGrid edges;             // of the outline, of every hole and of the cuts
            CutFaceGrid outlineNodes;
        };

        // Cuts a ring into triangles, one corner after the other. It uses every corner, also those in the middle of a
        // straight side: the triangles on the other side of the outline end there.
        class EarClipper
        {
        public:
            EarClipper(const Points& corners, Ring ring, double flatDistance, std::vector<uint32_t>& triangles)
                : corners(corners), flatDistance(flatDistance), triangles(triangles)
                , clockwise(signedArea(corners, ring) < 0.0), blockers(pointsOf(corners, ring))
                , blocks(ring.size(), 0)
            {
                if (clockwise) std::ranges::reverse(ring);
                const uint32_t count = static_cast<uint32_t>(ring.size());
                nodes.reserve(count);
                for (uint32_t i = 0; i < count; ++i)
                    nodes.push_back({ring[i], (i + count - 1) % count, (i + 1) % count});
                for (uint32_t i = 0; i < count; ++i)
                    updateBlocker(i);
            }

            void run()
            {
                uint32_t left = static_cast<uint32_t>(nodes.size());
                if (left < 3) return;
                uint32_t current = 0;
                for (; left > 3; --left)
                {
                    const uint32_t ear = findEar(current, left);
                    emit(ear);
                    const uint32_t previous = nodes[ear].previous;
                    const uint32_t next = nodes[ear].next;
                    nodes[previous].next = next;
                    nodes[next].previous = previous;
                    blocks[ear] &= ~blocking;
                    updateBlocker(previous);
                    updateBlocker(next);
                    current = nodes[next].next; // not the same corner again and again: fewer needles
                }
                emit(current);
            }

        private:
            struct Node
            {
                uint32_t corner;
                uint32_t previous;
                uint32_t next;
            };

            const glm::dvec2& at(uint32_t node) const { return corners[nodes[node].corner]; }

            // How far the corner stands out from the line between its neighbours; negative when it is a notch.
            double height(uint32_t node) const
            {
                const glm::dvec2& before = at(nodes[node].previous);
                const glm::dvec2& after = at(nodes[node].next);
                const double base = glm::distance(before, after);
                return base > 0.0 ? turn(before, at(node), after) / base : 0.0;
            }

            // Only a corner that is no clear one can lie in an ear.
            void updateBlocker(uint32_t node)
            {
                if (height(node) > flatDistance)
                {
                    blocks[node] &= ~blocking;
                    return;
                }
                if (!(blocks[node] & known)) blockers.add(node, at(node));
                blocks[node] = known | blocking;
            }

            uint32_t findEar(uint32_t start, uint32_t left) const
            {
                for (const double tolerance : {flatDistance, 0.0})
                {
                    uint32_t node = start;
                    for (uint32_t i = 0; i < left; ++i, node = nodes[node].next)
                        if (isEar(node, tolerance)) return node;
                }
                // The ring is flat or crosses itself. Any corner keeps every edge in one triangle, so take the one
                // with the smallest triangle.
                uint32_t best = start;
                double bestArea = std::abs(areaAt(start));
                uint32_t node = nodes[start].next;
                for (uint32_t i = 1; i < left; ++i, node = nodes[node].next)
                {
                    const double area = std::abs(areaAt(node));
                    if (area < bestArea)
                    {
                        bestArea = area;
                        best = node;
                    }
                }
                return best;
            }

            double areaAt(uint32_t node) const
            {
                return turn(at(nodes[node].previous), at(node), at(nodes[node].next));
            }

            bool isEar(uint32_t node, double tolerance) const
            {
                if (height(node) <= tolerance) return false;
                const uint32_t cornerA = nodes[nodes[node].previous].corner;
                const uint32_t cornerB = nodes[node].corner;
                const uint32_t cornerC = nodes[nodes[node].next].corner;
                const glm::dvec2& a = corners[cornerA];
                const glm::dvec2& b = corners[cornerB];
                const glm::dvec2& c = corners[cornerC];
                const double ab = glm::distance(a, b);
                const double bc = glm::distance(b, c);
                const double ca = glm::distance(c, a);
                // The triangle with every side moved out by the tolerance: larger, around the centre of its incircle.
                const double grown = 1.0 + tolerance * (ab + bc + ca) / turn(a, b, c);
                const glm::dvec2 centre = (a * bc + b * ca + c * ab) / (ab + bc + ca);
                const std::array triangle{centre + (a - centre) * grown, centre + (b - centre) * grown,
                                          centre + (c - centre) * grown};
                return !blockers.any(triangle, flatDistance, [&](uint32_t blocker)
                {
                    if (!(blocks[blocker] & blocking)) return false;
                    const uint32_t corner = nodes[blocker].corner;
                    if (corner == cornerA || corner == cornerB || corner == cornerC) return false;
                    const glm::dvec2& point = corners[corner];
                    return turn(a, b, point) > -tolerance * ab && turn(b, c, point) > -tolerance * bc &&
                        turn(c, a, point) > -tolerance * ca;
                });
            }

            void emit(uint32_t node)
            {
                const uint32_t a = nodes[nodes[node].previous].corner;
                const uint32_t b = nodes[node].corner;
                const uint32_t c = nodes[nodes[node].next].corner;
                if (a == b || b == c || c == a) return;
                triangles.insert(triangles.end(), {a, clockwise ? c : b, clockwise ? b : c});
            }

            const Points& corners;
            const double flatDistance;
            std::vector<uint32_t>& triangles;
            const bool clockwise;
            std::vector<Node> nodes;
            CutFaceGrid blockers;           // every node that was no clear corner at some time
            std::vector<uint8_t> blocks;    // per node: known to the grid, blocking now
            static constexpr uint8_t known = 1;
            static constexpr uint8_t blocking = 2;
        };

        struct Area
        {
            Ring outline;
            Box box;
            double size;
            std::vector<Ring> holes;
        };
    }

    CutFace fillCutFace(std::span<const glm::dvec2> edgePoints, double weldDistance)
    {
        CutFace face;
        if (edgePoints.size() < 2 || !(weldDistance > 0.0)) return face;
        const auto isFinite = [](const glm::dvec2& point) { return std::isfinite(point.x) && std::isfinite(point.y); };
        if (!std::ranges::all_of(edgePoints, isFinite)) return face;
        weldCorners(edgePoints, weldDistance, face);

        Points corners;
        corners.reserve(face.corners.size());
        for (const uint32_t point : face.corners)
            corners.push_back(edgePoints[point] - edgePoints.front());

        std::vector<Area> areas;
        std::vector<Ring> holes;
        for (EdgeWalker::Trace& trace : EdgeWalker(corners, face.cornerOf).walk())
        {
            const double size = signedArea(corners, trace.ring);
            if (!trace.closed && std::abs(size) <= weldDistance * lengthOf(corners, trace.ring)) continue;
            if (trace.closed && size < 0.0)
                holes.push_back(std::move(trace.ring));
            else
            {
                const Box box = boxOf(corners, trace.ring);
                areas.push_back({std::move(trace.ring), box, size, {}});
            }
        }

        const double flatDistance = weldDistance * 0.1;
        for (Ring& hole : holes)
        {
            Area* owner = nullptr;
            for (Area& area : areas)
                if (area.size > 0.0 && (!owner || area.size < owner->size) &&
                    contains(corners, area.outline, area.box, hole))
                    owner = &area;
            if (owner)
                owner->holes.push_back(std::move(hole));
            else
                EarClipper(corners, std::move(hole), flatDistance, face.triangles).run();
        }

        std::vector<uint32_t> nodeAt(corners.size(), none);
        for (Area& area : areas)
        {
            std::ranges::stable_sort(area.holes, std::greater{}, [&](const Ring& hole)
            {
                return corners[hole[rightmost(corners, hole)]].x;
            });
            if (!area.holes.empty())
            {
                HoleJoiner joiner(corners, area.outline, area.holes, weldDistance, nodeAt);
                for (const Ring& hole : area.holes)
                    if (!joiner.join(hole)) EarClipper(corners, hole, flatDistance, face.triangles).run();
                area.outline = joiner.outline();
            }
            EarClipper(corners, std::move(area.outline), flatDistance, face.triangles).run();
        }
        return face;
    }
}
