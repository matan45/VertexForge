#pragma once

#include <doctest.h>

#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>

// A second path to a folder, for the lifetime of the object.
class Junction
{
public:
    explicit Junction(const std::filesystem::path& folder)
        : link(std::filesystem::path(folder) += "_link")
    {
        remove();
        const std::string command = "mklink /J \"" + std::filesystem::path(link).make_preferred().string() + "\" \"" +
            std::filesystem::path(folder).make_preferred().string() + "\" >nul";
        REQUIRE(std::system(command.c_str()) == 0);
    }
    ~Junction() { remove(); }
    Junction(const Junction&) = delete;
    Junction& operator=(const Junction&) = delete;

    const std::filesystem::path& path() const { return link; }

private:
    void remove() const
    {
        std::error_code ec;
        std::filesystem::remove(link, ec); // only the link
    }

    std::filesystem::path link;
};
