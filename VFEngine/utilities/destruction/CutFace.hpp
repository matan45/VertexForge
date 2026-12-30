#pragma once
#include <glm/vec2.hpp>
#include <cstdint>
#include <span>
#include <vector>

namespace destruction
{
    // VK-1844: the triangles that close what a plane cut leaves open, in the plane's own 2D frame.
    struct CutFace
    {
        std::vector<uint32_t> corners;   // per corner, the first of the given points that lies in it
        std::vector<uint32_t> cornerOf;  // per given point, its corner
        std::vector<uint32_t> triangles; // three corners each, counterclockwise around a filled area
    };

    // Two points per edge: edge i runs from point 2i to point 2i + 1, with the area to fill on its left. Points closer
    // than `weldDistance` are one corner, so the edges may come in any order and share no point index.
    //
    // Every edge that has no counterpart in the other direction ends up in exactly one triangle, whatever its shape: a
    // concave outline, several outlines, holes, an outline around nothing (filled the other way round). Edges that form
    // no closed outline (an open mesh) are closed by a straight line, unless they are one themselves.
    CutFace fillCutFace(std::span<const glm::dvec2> edgePoints, double weldDistance);
}
