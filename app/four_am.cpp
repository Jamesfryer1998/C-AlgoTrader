#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>
#include "../src/morning/MorningRun.hpp"
#include "../src/four_am/FourAmRun.hpp"
#include "../src/util/Config.hpp"
#include "../src/util/Defaults.hpp"
#include "../src/util/DotEnv.hpp"
#include "../src/util/SaveData.hpp"

/*
 * The 04:00 restart: when the pre-market opens after a thin night, does its first burst overshoot the night's
 * price and settle back? Rules in config/four_am.json; see FourAmRun. Same options as morning_app.
 */

namespace
{
    const std::string FOUR_AM_CONFIG = "/config/four_am.json";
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
        FourAmRun::printUsage(std::cerr);
        return 1;
    }
    if (options.showHelp)
    {
        FourAmRun::printUsage(std::cout);
        return 0;
    }

    try
    {
        Config config;
        DotEnv::load(config.getProjectRoot() + "/.env");
        json algoConfig = config.loadConfig();
        std::ifstream fourAmFile(config.getProjectRoot() + FOUR_AM_CONFIG);
        json fourAmConfig = json::parse(fourAmFile);
        std::string dataRoot = config.getProjectRoot() + "/" + algoConfig.value("marketDataBasePath", Defaults::DATA_FOLDER);
        SaveData::configure(dataRoot, algoConfig.value("data_limit_gb", SaveData::DEFAULT_LIMIT_GB));
        return FourAmRun(algoConfig, fourAmConfig, dataRoot).run(options);
    }
    catch (const std::exception& e)
    {
        std::cerr << "ERROR - " << e.what() << std::endl;
        return 1;
    }
}
