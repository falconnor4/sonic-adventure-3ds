/* Run in a temporary directory: c++ -std=c++17 engine/tests/sa3ds_save.cpp
 * and run the resulting binary in an empty scratch directory. */
#include "../3ds/save_file.h"
#include <assert.h>
#include <stdlib.h>
#include <unistd.h>
#include <fstream>

static std::string read_file(const char *name)
{
    std::ifstream file(name);
    std::string text;

    file >> text;
    return text;
}

int main()
{
    /* Use a fresh directory, even when run from the source tree. */
    char directory[] = "sa3ds-save-XXXXXX";
    const char *root = mkdtemp(directory);
    assert(root);
    std::string path = std::string(root) + "/card.bin";
    std::string backup = path + ".sa3ds-prev";
    std::string fresh = path + ".new";
    const char *card = path.c_str();

    assert(sa3ds_save::recover(card));
    std::ofstream(fresh) << "original";
    assert(sa3ds_save::install(card, fresh.c_str()));
    assert(read_file(card) == "original");

    /* A failed second rename must put the old card back. */
    assert(!sa3ds_save::install(card, fresh.c_str()));
    assert(read_file(card) == "original");

    /* Power loss after the first rename, before the second. */
    assert(rename(card, backup.c_str()) == 0);
    std::ofstream(fresh) << "uncommitted";
    assert(sa3ds_save::recover(card));
    assert(read_file(card) == "original");

    /* Power loss after the second rename, before backup cleanup. */
    assert(rename(card, backup.c_str()) == 0);
    assert(rename(fresh.c_str(), card) == 0);
    assert(sa3ds_save::recover(card));
    assert(read_file(card) == "uncommitted");
    std::ofstream(fresh) << "final";
    assert(sa3ds_save::install(card, fresh.c_str()));
    assert(read_file(card) == "final");
    assert(read_file(backup.c_str()).empty());

    assert(remove(card) == 0);
    assert(remove(root) == 0);
}
