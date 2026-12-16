#include <iostream>

#include "../common/config.h"
#include <galay/cpp/galay-mongo/sync/mongo_client.h>

using namespace galay::mongo;

int main()
{
    const auto cfg = mongo_example::load_mongo_config_from_env();

    MongoClient session;
    auto connected = session.connect(cfg);
    if (!connected) {
        std::cerr << "Connect failed: " << connected.error().message() << std::endl;
        return 1;
    }

    auto ping = session.ping(cfg.database);
    if (!ping) {
        std::cerr << "Ping failed: " << ping.error().message() << std::endl;
        session.close();
        return 1;
    }

    std::cout << "Mongo ping OK" << std::endl;
    session.close();
    return 0;
}
