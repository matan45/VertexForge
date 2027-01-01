#pragma once
#include <glm/common.hpp>
#include <glm/vec2.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace destruction
{
    // Finds what lies near a point, a line or a triangle of a cut without a look at everything else (VK-1957). Every
    // column holds about equally many of the given points, and so does every row. So no cell is crowded, also when most
    // points lie close together and a few far away. An entry is in every cell that its shape passes, so a visit can
    // meet it twice.
    class CutFaceGrid
    {
    public:
        explicit CutFaceGrid(const std::vector<glm::dvec2>& points)
        {
            std::vector<double> x;
            std::vector<double> y;
            x.reserve(points.size());
            y.reserve(points.size());
            for (const glm::dvec2& point : points)
            {
                x.push_back(point.x);
                y.push_back(point.y);
            }
            const auto side = static_cast<size_t>(std::sqrt(static_cast<double>(points.size()) * 0.5));
            columnBorders = bordersOf(std::move(x), side);
            rowBorders = bordersOf(std::move(y), side);
            heads.assign(columns() * rows(), none);
            entries.reserve(points.size());
        }

        void add(uint32_t value, const glm::dvec2& point)
        {
            push(value, columnOf(point.x), rowOf(point.y));
        }

        void add(uint32_t value, const glm::dvec2& from, const glm::dvec2& to, double margin)
        {
            const std::array shape{from, to};
            forCells(shape, margin, [&](size_t column, size_t row)
            {
                push(value, column, row);
                return false;
            });
        }

        // Whether `visit` returns true for an entry of the cells within `margin` of the line or triangle. It stops
        // there.
        template <size_t Count, typename Visit>
        bool any(const std::array<glm::dvec2, Count>& shape, double margin, Visit&& visit) const
        {
            return forCells(shape, margin, [&](size_t column, size_t row) { return anyIn(column, row, visit); });
        }

        // Visits every entry, the cells around the point first. Again and again `isDone(radius)` learns that all
        // entries nearer than that radius were visited, and ends the search when it returns true.
        template <typename Visit, typename IsDone>
        void visitAround(const glm::dvec2& point, Visit&& visit, IsDone&& isDone) const
        {
            const auto visitCells = [&](size_t firstColumn, size_t lastColumn, size_t firstRow, size_t lastRow)
            {
                for (size_t row = firstRow; row <= lastRow; ++row)
                    for (size_t column = firstColumn; column <= lastColumn; ++column)
                        anyIn(column, row, [&](uint32_t value)
                        {
                            visit(value);
                            return false;
                        });
            };
            size_t left = columnOf(point.x);
            size_t right = left;
            size_t bottom = rowOf(point.y);
            size_t top = bottom;
            visitCells(left, right, bottom, top);
            for (;;)
            {
                const double toLeft = left > 0 ? point.x - columnBorders[left - 1] : infinity;
                const double toRight = right < columnBorders.size() ? columnBorders[right] - point.x : infinity;
                const double toBottom = bottom > 0 ? point.y - rowBorders[bottom - 1] : infinity;
                const double toTop = top < rowBorders.size() ? rowBorders[top] - point.y : infinity;
                const double radius = std::min({toLeft, toRight, toBottom, toTop});
                if (isDone(radius) || radius == infinity) return;
                if (radius == toLeft)
                {
                    --left;
                    visitCells(left, left, bottom, top);
                }
                else if (radius == toRight)
                {
                    ++right;
                    visitCells(right, right, bottom, top);
                }
                else if (radius == toBottom)
                {
                    --bottom;
                    visitCells(left, right, bottom, bottom);
                }
                else
                {
                    ++top;
                    visitCells(left, right, top, top);
                }
            }
        }

    private:
        static constexpr uint32_t none = UINT32_MAX;
        static constexpr double infinity = std::numeric_limits<double>::infinity();

        struct Entry
        {
            uint32_t value;
            uint32_t next;
        };

        // Where the second part begins, the third one, and so on. Fewer parts when many values are the same.
        static std::vector<double> bordersOf(std::vector<double> values, size_t parts)
        {
            std::ranges::sort(values);
            std::vector<double> borders;
            for (size_t i = 1; i < parts; ++i)
            {
                const double value = values[i * values.size() / parts];
                if (value > (borders.empty() ? values.front() : borders.back())) borders.push_back(value);
            }
            return borders;
        }

        static size_t partOf(const std::vector<double>& borders, double value)
        {
            return static_cast<size_t>(std::ranges::upper_bound(borders, value) - borders.begin());
        }

        size_t columns() const { return columnBorders.size() + 1; }
        size_t rows() const { return rowBorders.size() + 1; }
        size_t columnOf(double x) const { return partOf(columnBorders, x); }
        size_t rowOf(double y) const { return partOf(rowBorders, y); }

        void push(uint32_t value, size_t column, size_t row)
        {
            uint32_t& head = heads[row * columns() + column];
            entries.push_back({value, head});
            head = static_cast<uint32_t>(entries.size() - 1);
        }

        template <typename Visit>
        bool anyIn(size_t column, size_t row, Visit&& visit) const
        {
            for (uint32_t i = heads[row * columns() + column]; i != none; i = entries[i].next)
                if (visit(entries[i].value)) return true;
            return false;
        }

        template <size_t Count, typename Visit>
        bool forCells(const std::array<glm::dvec2, Count>& shape, double margin, Visit&& visit) const
        {
            double low = infinity;
            double high = -infinity;
            for (const glm::dvec2& point : shape)
            {
                low = std::min(low, point.y);
                high = std::max(high, point.y);
            }
            const size_t lastRow = rowOf(high + margin);
            for (size_t row = rowOf(low - margin); row <= lastRow; ++row)
            {
                // What the shape covers of the row. The outermost rows have no end.
                const double bottom = row > 0 ? rowBorders[row - 1] - margin : -infinity;
                const double top = row < rowBorders.size() ? rowBorders[row] + margin : infinity;
                double left = infinity;
                double right = -infinity;
                for (size_t i = 0; i < (Count > 2 ? Count : 1); ++i)
                {
                    const glm::dvec2& from = shape[i];
                    const glm::dvec2 line = shape[(i + 1) % Count] - from;
                    double first = 0.0;
                    double last = 1.0;
                    if (line.y != 0.0)
                    {
                        const double atBottom = (bottom - from.y) / line.y;
                        const double atTop = (top - from.y) / line.y;
                        first = std::max(first, std::min(atBottom, atTop));
                        last = std::min(last, std::max(atBottom, atTop));
                    }
                    else if (from.y < bottom || from.y > top)
                        continue;
                    if (first > last) continue;
                    left = std::min(left, from.x + line.x * (line.x > 0.0 ? first : last));
                    right = std::max(right, from.x + line.x * (line.x > 0.0 ? last : first));
                }
                if (left > right) continue;
                const size_t lastColumn = columnOf(right + margin);
                for (size_t column = columnOf(left - margin); column <= lastColumn; ++column)
                    if (visit(column, row)) return true;
            }
            return false;
        }

        std::vector<double> columnBorders; // between two columns; a point on a border is in the right one
        std::vector<double> rowBorders;
        std::vector<uint32_t> heads; // per cell, its last entry
        std::vector<Entry> entries;
    };
}
