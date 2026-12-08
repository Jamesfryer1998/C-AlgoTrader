#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>
#include "../src/morning/MorningRun.hpp"
#include "../src/overnight/OvernightRun.hpp"
#include "../src/util/Config.hpp"
#include "../src/util/Defaults.hpp"
#include "../src/util/DotEnv.hpp"
#include "../src/util/SaveData.hpp"

/*
 * The 23/5 night session: does holding stocks through the night, or trading the live rules at night, pay after
 * the night's wider spreads? Rules in config/overnight.json; see OvernightRun. Same options as morning_app.
 */

namespace
{
    const std::string OVERNIGHT_CONFIG = "/config/overnight.json";
}

int main(int argc, char* argv[])
{
    MorningRun::Options options;
    try
    {
        options = MorningRun::parse(std::vector<std::string>(argv + 1, argv + argc));
    }
    catch (const std::invalid_argument& e)
    {
        std::cerr << e.what() << "\n\n";
        OvernightRun::printUsage(std::cerr);
        return 1;
    }
    if (options.showHelp)
    {
        OvernightRun::printUsage(std::cout);
        return 0;
    }

    try
    {
        Config config;
        DotEnv::load(config.getProjectRoot() + "/.env");
        json algoConfig = config.loadConfig();
        std::ifstream overnightFile(config.getProjectRoot() + OVERNIGHT_CONFIG);
        json overnightConfig = json::parse(overnightFile);
        std::string dataRoot = config.getProjectRoot() + "/" + algoConfig.value("marketDataBasePath", Defaults::DATA_FOLDER);
        SaveData::configure(dataRoot, algoConfig.value("data_limit_gb", SaveData::DEFAULT_LIMIT_GB));
        return OvernightRun(algoConfig, overnightConfig, dataRoot).run(options);
    }
    catch (const std::exception& e)
    {
        std::cerr << "ERROR - " << e.what() << std::endl;
        return 1;
    }
}
