// E2 publisher checks over a directory store (CDN_DESIGN E2): deterministic pieces, upload only what is missing,
// signatures, the channel and floor rules, every uploaded byte re-checked, and one must-fail per refusal. No network.
#include <echo/nevr/nevr_trust.hpp>
#include "publish_fixtures.hpp"

int main(int, char**) {
    const fs::path root = test_root("e2_publish");
    std::error_code ec;
    const fs::path pkgs = root / "pkgs", bucket = root / "bucket", scratch = root / "scratch";
    fs::create_directories(bucket);

    pub::SortedStockList stock;
    stock.keys = {{0x9999, 0x1}};
    stock.sort();

    // Keys
    const fs::path key_path = root / "author.key";
    check(pub::write_new_key(key_path).ok(), "keygen writes a seed file");
    must_fail(pub::write_new_key(key_path), "PUBLISH.KEYGEN", "keygen never overwrites an existing key");
    const auto key = pub::load_key(key_path);
    check(key.ok(), "the seed file loads");
    const std::string pub_line = pub::public_key_line(key.value());

    // Signatures verify with ours src/nevr/minisign.cpp; a tampered message does not.
    {
        const std::string msg = "{\"x\":1}";
        const auto sig = pub::sign_minisign(key.value(), std::span(reinterpret_cast<const u8*>(msg.data()), msg.size()), "t");
        const auto pin = echo::nevr::parse_minisign_public_key("k", pub_line);
        const std::vector<std::string> none;
        check(pin.ok() && echo::nevr::verify_minisign(std::span(reinterpret_cast<const u8*>(msg.data()), msg.size()), sig,
                                                      std::span(&pin.value(), 1), none) == echo::nevr::SigCheck::Ok,
              "minisign ED output verifies with src/nevr/minisign.cpp");
        std::string bad = msg;
        bad[5] = '2';
        check(echo::nevr::verify_minisign(std::span(reinterpret_cast<const u8*>(bad.data()), bad.size()), sig, std::span(&pin.value(), 1),
                                          none) == echo::nevr::SigCheck::BadSignature,
              "a changed message fails the signature");
    }

    // Deterministic pieces that concatenate to the member.
    Package base;
    base.records = base_records();
    base.scripts = {{0x00aa11bb22cc33ddull, record_bytes(77, 40000)}};
    const fs::path v1 = write_package(pkgs / "v1", base);
    const auto a = pub::split_nevrmap(v1, stock, scratch / "a");
    const auto b = pub::split_nevrmap(v1, stock, scratch / "b");
    check(a.ok() && b.ok(), "the package splits");
    bool same = a.value().index_json == b.value().index_json && a.value().pieces.size() == b.value().pieces.size();
    for (std::size_t i = 0; same && i < a.value().pieces.size(); ++i) same = a.value().pieces[i].sha256 == b.value().pieces[i].sha256;
    check(same, "two splits give the same index bytes and pieces");
    const std::size_t set_pieces = a.value().pieces.size() - 1;
    check(set_pieces >= 3, "the set is cut into several pieces");
    {
        std::vector<u8> joined, part;
        bool sizes_ok = true;
        for (std::size_t i = 0; i < set_pieces; ++i) {
            const auto& p = a.value().pieces[i];
            pub::detail::read_range(p.file, p.offset, p.size, &part);
            joined.insert(joined.end(), part.begin(), part.end());
            sizes_ok = sizes_ok && p.size <= (8u << 20);
        }
        check(sha_hex(joined) == a.value().member_sha256[0] && sizes_ok, "the set's pieces concatenate to the member, each at most 8 MiB");
    }

    pub::ChannelOptions opts;
    auto store = pub::dir_store(bucket);
    opts.store = store.get();
    opts.key = key.value();
    opts.channel = "test-channel";
    const std::vector<fs::path> one = {v1};

    // The channel: nothing publishes into a bucket that names none, and init creates serial 1 (Rev 3, AUDIT3 finding 2).
    must_fail(pub::publish(opts, one, stock, nullptr, scratch / "p0"), "PUBLISH.NO_CHANNEL", "the first publish to an empty bucket needs init");
    {
        pub::ChannelOptions bad = opts;
        bad.channel = "Test_Channel";
        must_fail(pub::init_channel(bad), "PUBLISH.ARGS", "a channel name nevr would refuse (bad_channel)");
    }
    const auto created = pub::init_channel(opts);
    check(created.ok() && created.value().manifest_written && created.value().serial == 1, "init --channel creates the channel at serial 1");
    const auto created_again = pub::init_channel(opts);
    check(created_again.ok() && !created_again.value().manifest_written && created_again.value().serial == 1, "init again is a no-op");
    {
        pub::ChannelOptions other_channel = opts;
        other_channel.channel = "other-channel";
        must_fail(pub::init_channel(other_channel), "PUBLISH.WRONG_CHANNEL", "init over another channel");
        must_fail(pub::refresh(other_channel), "PUBLISH.WRONG_CHANNEL", "a refresh for another channel");
    }

    const auto first = pub::publish(opts, one, stock, nullptr, scratch / "p1");
    check(first.ok() && first.value().manifest_written && first.value().serial == 2 && first.value().uploaded == a.value().pieces.size() + 2,
          "the first publish uploads every piece, the thumbnail and the index, then signs serial 2");
    const auto verified = pub::verify_channel(*store, pub_line, opts.channel);
    check(verified.ok() && verified.value().serial == 2, "verify: the signature checks and every reached blob re-hashes");

    const auto again = pub::publish(opts, one, stock, nullptr, scratch / "p2");
    check(again.ok() && again.value().uploaded == 0 && !again.value().manifest_written, "an unchanged re-publish uploads 0 blobs and signs nothing");

    // One record changed, version bumped: only the pieces holding it (and the new index) go up.
    Package changed = base;
    changed.version = "1.1.0";
    changed.records[30].bytes[100] ^= 0xFF;
    const fs::path v2 = write_package(pkgs / "v2", changed);
    const auto c = pub::split_nevrmap(v2, stock, scratch / "c");
    std::set<std::string> old_pieces;
    for (const auto& p : a.value().pieces) old_pieces.insert(p.sha256);
    u64 new_pieces = 0;
    for (const auto& p : c.value().pieces) new_pieces += old_pieces.count(p.sha256) ? 0 : 1;
    const std::vector<fs::path> two = {v2};
    const auto delta = pub::publish(opts, two, stock, nullptr, scratch / "p3");
    check(delta.ok() && new_pieces >= 1 && new_pieces <= 2 && delta.value().uploaded == new_pieces + 1 && delta.value().serial == 3,
          "a one-record change uploads only the changed pieces plus the index");
    std::printf("      changed pieces %llu of %zu\n", static_cast<unsigned long long>(new_pieces), c.value().pieces.size());

    // A lost manifest response: re-running the same publish is a successful no-op (audit 13).
    const auto rerun = pub::publish(opts, two, stock, nullptr, scratch / "p4");
    check(rerun.ok() && !rerun.value().manifest_written && rerun.value().serial == 3, "a re-run after a lost response is a no-op");

    // Must-fails: entries.
    must_fail(pub::publish(opts, one, stock, nullptr, scratch / "p5"), "PUBLISH.VERSION_DOWN", "an older version (a replayed entry)");
    {
        Package reuse = changed;
        reuse.records[2].bytes[0] ^= 1;
        const std::vector<fs::path> p = {write_package(pkgs / "reuse", reuse)};
        must_fail(pub::publish(opts, p, stock, nullptr, scratch / "p6"), "PUBLISH.VERSION_REUSE", "the same version with another index");
    }
    {
        pub::SortedStockList with_key = stock;
        with_key.keys.push_back({base.records[5].type, base.records[5].name});
        with_key.sort();
        must_fail(pub::split_nevrmap(v1, with_key, scratch / "s1"), "PUBLISH.STOCK_KEY", "a stock key in the set");
        pub::SortedStockList with_bytes = stock;
        with_bytes.bytes.push_back(pub::detail::sha256_of(base.records[7].bytes));
        with_bytes.sort();
        must_fail(pub::split_nevrmap(v1, with_bytes, scratch / "s2"), "PUBLISH.STOCK_BYTES", "a stock file's bytes in a record");
        pub::SortedStockList with_script = stock;
        with_script.script_hashes.push_back(0x00aa11bb22cc33ddull);
        with_script.sort();
        must_fail(pub::split_nevrmap(v1, with_script, scratch / "s3"), "PUBLISH.STOCK_SCRIPT", "a stock script hash");
        pub::SortedStockList with_dll = stock;
        with_dll.script_files.push_back(pub::detail::sha256_of(base.scripts[0].second));
        with_dll.sort();
        must_fail(pub::split_nevrmap(v1, with_dll, scratch / "s4"), "PUBLISH.STOCK_SCRIPT", "a stock script file");
        // CDN_DESIGN 5.4: a copied run of a game file inside an authored record or script, found by E0's block index at
        // any offset. The blocks start unaligned, so only the rolling check finds them.
        constexpr std::size_t block = echo::nevrmap::kStockBlockSize;
        pub::SortedStockList with_block = stock;
        with_block.block_index.blocks.push_back(stock_block_of(std::span<const u8>(base.records[9].bytes).subspan(5003, block)));
        must_fail(pub::split_nevrmap(v1, with_block, scratch / "s7"), "PUBLISH.STOCK_BLOCKS", "a stock block inside a record");
        pub::SortedStockList script_block = stock;
        script_block.block_index.blocks.push_back(stock_block_of(std::span<const u8>(base.scripts[0].second).subspan(9001, block)));
        must_fail(pub::split_nevrmap(v1, script_block, scratch / "s8"), "PUBLISH.STOCK_BLOCKS", "a stock block inside a script");
        const std::vector<u8> elsewhere = record_bytes(991, block);
        pub::SortedStockList other_block = stock;
        other_block.block_index.blocks.push_back(stock_block_of(elsewhere));
        check(pub::split_nevrmap(v1, other_block, scratch / "s9").ok(), "a block index without the package's bytes passes it");

        // The CLI reads E0's ECSH2 file; the same block is found through it, and a list without blocks is refused.
        echo::dist::StockHashes hashes;
        hashes.blocks = with_block.block_index.blocks;
        const fs::path ecsh2 = root / "stock.ecsh2";
        check(echo::dist::write_stock_hashes(hashes, ecsh2).ok(), "an ECSH2 list writes");
        const auto loaded = pub::load_stock_list(ecsh2);
        check(loaded.ok(), "load_stock_list reads an ECSH2 list");
        if (loaded.ok()) {
            must_fail(pub::split_nevrmap(v1, *loaded.value(), scratch / "s10"), "PUBLISH.STOCK_BLOCKS", "a stock block found through the ECSH2 file");
        }
        const fs::path no_blocks = root / "stock_no_blocks.ecsh2";
        check(echo::dist::write_stock_hashes(echo::dist::StockHashes{}, no_blocks).ok(), "an empty list writes");
        must_fail(pub::load_stock_list(no_blocks), "PUBLISH.STOCK_UNAVAILABLE", "a list without a block index");
        // Quest packages are checked against the PC list too (finding 6).
        Package quest = base;
        quest.platform = "android-arm64";
        quest.scripts.clear();
        const std::vector<fs::path> q = {write_package(pkgs / "quest", quest)};
        pub::SortedStockList quest_list;
        quest_list.sort();
        must_fail(pub::publish(opts, q, with_bytes, &quest_list, scratch / "s5"), "PUBLISH.STOCK_BYTES", "a Quest record equal to PC stock");
        must_fail(pub::publish(opts, q, stock, nullptr, scratch / "s6"), "PUBLISH.ARGS", "a Quest package without the Quest list");
    }
    {
        Package over = base;
        over.overrides = 1;
        must_fail(pub::split_nevrmap(write_package(pkgs / "over", over), stock, scratch / "o1"), "PUBLISH.OVERRIDE", "an override table");
        Package extra = base;
        extra.extra_entries = {{"set/nul", {1}}};
        must_fail(pub::split_nevrmap(write_package(pkgs / "extra", extra), stock, scratch / "o2"), "PUBLISH.UNKNOWN_MEMBER", "an unlisted member");
    }
    {
        Package other = base;
        other.id = "othermap";
        other.records = {{0x2000, 0x1, record_bytes(900, 1000)}};
        const std::vector<fs::path> p = {write_package(pkgs / "other", other)};
        must_fail(pub::publish(opts, p, stock, nullptr, scratch / "t1"), "PUBLISH.SCRIPT_HASH_TAKEN", "a script hash another id ships");
        Package quest = changed;
        quest.platform = "android-arm64";
        quest.scripts.clear();
        quest.source = std::string(64, 'b');
        pub::SortedStockList quest_list;
        quest_list.sort();
        const std::vector<fs::path> q = {write_package(pkgs / "quest2", quest)};
        must_fail(pub::publish(opts, q, stock, &quest_list, scratch / "t2"), "PUBLISH.SOURCE_MISMATCH", "the other platform's version from another source");
    }

    // Must-fails: the channel object.
    const fs::path signed_path = bucket / "v1/maps/manifest.signed";
    const std::vector<u8> good = read_file(signed_path);
    {
        std::vector<u8> tampered = good;
        tampered[tampered.size() - 3] ^= 1;
        write_file(signed_path, tampered);
        must_fail(pub::verify_channel(*store, pub_line, opts.channel), "PUBLISH.BAD_SIGNATURE", "verify: a tampered manifest");
        must_fail(pub::publish(opts, two, stock, nullptr, scratch / "m1"), "PUBLISH.BAD_SIGNATURE", "publish never merges over a tampered manifest");
        write_file(signed_path, read_file(bucket / "v1/maps/manifests/1.signed"));
        must_fail(pub::verify_channel(*store, pub_line, opts.channel), "PUBLISH.REPLAY", "verify: serial 1 replayed after serial 3");
        must_fail(pub::publish(opts, two, stock, nullptr, scratch / "m2"), "PUBLISH.REPLAY", "publish: serial 1 replayed after serial 3");
        write_file(signed_path, good);
    }
    must_fail(pub::verify_channel(*store, pub_line, opts.channel, std::chrono::system_clock::now() + std::chrono::hours(24 * 91)), "PUBLISH.EXPIRED",
              "verify: an expired manifest");
    {
        pub::ChannelOptions zero = opts;
        zero.expires_days = 0;
        must_fail(pub::refresh(zero), "PUBLISH.ARGS", "refresh refuses to sign an already expired manifest");
    }
    {
        const auto current = store->get(pub::kSignedManifestKey);
        const std::string stale = "0000";
        const std::vector<u8> body = {1};
        must_fail(store->put(pub::kSignedManifestKey, body, "x", stale), "PUBLISH.PRECONDITION", "If-Match on a stale etag");
        check(store->put(pub::kSignedManifestKey, current.value()->bytes, "x", current.value()->etag).ok(), "If-Match on the current etag writes");
    }

    // Another signer: refused unless the old key is named; then the new key owns the channel.
    {
        const fs::path key2_path = root / "second.key";
        pub::write_new_key(key2_path);
        pub::ChannelOptions other = opts;
        other.key = pub::load_key(key2_path).value();
        must_fail(pub::refresh(other), "PUBLISH.KEY_MISMATCH", "a second key without --rotate");
        other.rotate_from = pub_line;
        const auto rotated = pub::refresh(other);
        check(rotated.ok() && rotated.value().serial == 4, "--rotate with the previous public key re-signs at serial 4");
        check(pub::verify_channel(*store, pub::public_key_line(other.key), opts.channel).ok(), "verify with the new key");
        must_fail(pub::verify_channel(*store, pub_line, opts.channel), "PUBLISH.KEY_MISMATCH", "the old key no longer verifies the channel");
    }

    // Revocation is signed into the next serial.
    {
        pub::ChannelOptions other = opts;
        other.key = pub::load_key(root / "second.key").value();
        const auto revoked = pub::revoke(other, "testmap");
        check(revoked.ok() && revoked.value().serial == 5, "revoke signs serial 5");
        must_fail(pub::verify_channel(*store, pub::public_key_line(other.key), "other-channel"), "PUBLISH.WRONG_CHANNEL",
                  "verify names the channel it expects");
        Package next = changed;
        next.version = "1.2.0";
        const std::vector<fs::path> p = {write_package(pkgs / "v3", next)};
        must_fail(pub::publish(other, p, stock, nullptr, scratch / "r1"), "PUBLISH.REVOKED", "a revoked id cannot publish");
    }


    // Every uploaded byte is re-checked (CODE_AUDIT_EC1 M2): bytes after the last frame, a skippable frame, the PNG.
    {
        constexpr std::size_t block = echo::nevrmap::kStockBlockSize;
        const std::vector<u8> stock_run = record_bytes(4242, block);
        pub::SortedStockList listed = stock;
        listed.block_index.blocks.push_back(stock_block_of(stock_run));
        Package trailing = base;
        trailing.trailing = stock_run;
        must_fail(pub::split_nevrmap(write_package(pkgs / "trail", trailing), listed, scratch / "g1"), "PUBLISH.SET_MALFORMED",
                  "a stock block after the last frame (frames must tile to the end)");
        Package skip = base;
        skip.skip_in_first = stock_run;
        must_fail(pub::split_nevrmap(write_package(pkgs / "skip", skip), stock, scratch / "g2"), "PUBLISH.SET_MALFORMED",
                  "a skippable zstd frame inside a chunk's span");
        Package stock_png = base;
        stock_png.thumbnail = minimal_png(stock_run);
        must_fail(pub::split_nevrmap(write_package(pkgs / "png1", stock_png), listed, scratch / "g3"), "PUBLISH.STOCK_BLOCKS",
                  "a thumbnail holding a stock block");
        pub::SortedStockList png_listed = stock;
        png_listed.bytes.push_back(pub::detail::sha256_of(stock_png.thumbnail));
        png_listed.sort();
        must_fail(pub::split_nevrmap(write_package(pkgs / "png2", stock_png), png_listed, scratch / "g4"), "PUBLISH.STOCK_BYTES",
                  "a thumbnail that is a stock file");
        Package not_png = base;
        not_png.thumbnail = {0x89, 'P', 'N', 'G', 1, 2, 3};
        must_fail(pub::split_nevrmap(write_package(pkgs / "png3", not_png), stock, scratch / "g5"), "PUBLISH.THUMBNAIL", "a thumbnail that is not a PNG");
    }

    // Recipes (CDN_DESIGN 5.4, M3): one recipe member, checked whole, every insert inside it, every `to` run checked.
    {
        const std::vector<u8> stock_file = record_bytes(5150, 16384);
        const std::vector<u8> stock_dll = record_bytes(5151, 9000);
        pub::SortedStockList own = stock;
        own.bytes.push_back(pub::detail::sha256_of(stock_file));
        own.script_files.push_back(pub::detail::sha256_of(stock_dll));
        own.sort();
        const std::string rekey = "[{\"hash\":\"0x00bb11bb22cc33dd\",\"stock_source\":\"0x00cc11bb22cc33dd\",\"stock_sha256\":\"" + sha_hex(stock_dll) + "\"}]";
        Package recipe = base;
        recipe.id = "recipemap";
        recipe.scripts.clear();
        recipe.records = {{0x2100, 0x1, record_bytes(950, 3000)}};
        recipe.recipe = record_bytes(951, 1024);
        recipe.derived = "[" + diff_recipe_json(stock_file, 1024) + "]";
        recipe.rekeyed = rekey;
        const fs::path good_recipe = write_package(pkgs / "recipe", recipe);
        const auto split_recipe = pub::split_nevrmap(good_recipe, own, scratch / "q0");
        check(split_recipe.ok() && split_recipe.value().script_hashes.size() == 1, "a diff recipe, its recipe member and a rekey split");
        must_fail(pub::split_nevrmap(good_recipe, stock, scratch / "q1"), "PUBLISH.REKEY_UNKNOWN_STOCK", "a rekey whose stock script is not stock");
        {
            Package no_rekey = recipe;
            no_rekey.rekeyed = "[]";
            must_fail(pub::split_nevrmap(write_package(pkgs / "q2", no_rekey), stock, scratch / "q2"), "PUBLISH.DERIVED_UNKNOWN_STOCK",
                      "a derived row whose stock source is not stock");
        }
        Package missing = recipe;
        missing.recipe.clear();
        must_fail(pub::split_nevrmap(write_package(pkgs / "q3", missing), own, scratch / "q3"), "PUBLISH.RECIPE_MEMBER", "an insert with no recipe member");
        Package extra_member = recipe;
        extra_member.derived.clear();
        must_fail(pub::split_nevrmap(write_package(pkgs / "q4", extra_member), own, scratch / "q4"), "PUBLISH.RECIPE_MEMBER",
                  "a recipe member no diff inserts from");
        Package twice = recipe;
        twice.recipe_listings = 2;
        must_fail(pub::split_nevrmap(write_package(pkgs / "q5", twice), own, scratch / "q5"), "PUBLISH.RECIPE_MEMBER", "two recipe members");
        Package outside = recipe;
        outside.recipe.resize(512);
        must_fail(pub::split_nevrmap(write_package(pkgs / "q6", outside), own, scratch / "q6"), "PUBLISH.RECIPE", "an insert range outside the member");
        constexpr std::size_t block = echo::nevrmap::kStockBlockSize;
        Package stock_insert = recipe;
        stock_insert.recipe = record_bytes(952, 5000);
        stock_insert.derived = "[" + diff_recipe_json(record_bytes(5150, 32768), 5000) + "]";
        pub::SortedStockList insert_block = own;
        insert_block.bytes.push_back(pub::detail::sha256_of(record_bytes(5150, 32768)));
        insert_block.block_index.blocks.push_back(stock_block_of(std::span<const u8>(stock_insert.recipe).subspan(300, block)));
        insert_block.sort();
        must_fail(pub::split_nevrmap(write_package(pkgs / "q8", stock_insert), insert_block, scratch / "q8"), "PUBLISH.STOCK_BLOCKS",
                  "a recipe member holding a stock block");
        // A fields recipe whose `to` values spell a stock block: 512 8-byte edits over a 32 KiB file.
        const std::vector<u8> big_stock = record_bytes(5160, 32768), to_run = record_bytes(5161, block);
        std::string ops;
        for (std::size_t i = 0; i < block / 8; ++i) {
            u64 to = 0;
            std::memcpy(&to, &to_run[i * 8], 8);
            ops += std::string(i ? "," : "") + "{\"at\":" + std::to_string(i * 8) + ",\"width\":8,\"to\":\"" + hash_text(to) + "\"}";
        }
        const std::string fields = "{\"type\":\"0x0000000000007000\",\"name\":\"0x0000000000007102\",\"stock\":{\"type\":\"0x0000000000007000\","
                                   "\"name\":\"0x0000000000007002\",\"sha256\":\"" + sha_hex(big_stock) + "\",\"size\":32768},\"result\":{\"sha256\":\""
                                   + std::string(64, 'd') + "\",\"size\":32768},\"edits\":{\"kind\":\"fields\",\"ops\":[" + ops + "]}}";
        Package to_package = recipe;
        to_package.recipe.clear();
        to_package.derived = "[" + fields + "]";
        pub::SortedStockList to_list = own;
        to_list.bytes.push_back(pub::detail::sha256_of(big_stock));
        to_list.sort();
        const fs::path to_path = write_package(pkgs / "q9", to_package);
        check(pub::split_nevrmap(to_path, to_list, scratch / "q9").ok(), "a fields recipe of authored `to` values passes");
        to_list.block_index.blocks.push_back(stock_block_of(to_run));
        must_fail(pub::split_nevrmap(to_path, to_list, scratch / "q10"), "PUBLISH.STOCK_BLOCKS", "a fields recipe whose `to` run is a stock block");
        Package with_from = to_package;
        with_from.derived = "[" + fields.substr(0, fields.find("\"width\":8,")) + "\"width\":8,\"from\":\"0x1\","
                            + fields.substr(fields.find("\"width\":8,") + 10) + "]";
        must_fail(pub::split_nevrmap(write_package(pkgs / "q11", with_from), to_list, scratch / "q11"), "PUBLISH.RECIPE",
                  "an op that carries `from` (stock bytes, ruling B1)");
    }

    // A second bucket: removal into `retired`, and the publisher's serial floor.
    {
        const fs::path bucket2 = root / "bucket2";
        fs::create_directories(bucket2);
        auto store2 = pub::dir_store(bucket2);
        pub::ChannelOptions o = opts;
        o.store = store2.get();
        o.floor_file = root / "author.key.test-channel.floor";
        check(pub::default_floor_file(key_path, "test-channel") == o.floor_file, "the default floor file sits beside the key");
        check(pub::init_channel(o).ok() && pub::publish(o, one, stock, nullptr, scratch / "f1").ok(), "init and publish into a new bucket");
        const auto removed = pub::remove_map(o, "testmap");
        check(removed.ok() && removed.value().serial == 3, "remove unlists the map at serial 3");
        must_fail(pub::remove_map(o, "testmap"), "PUBLISH.NOT_LISTED", "removing an unlisted map");
        must_fail(pub::publish(o, one, stock, nullptr, scratch / "f2"), "PUBLISH.VERSION_DOWN", "re-listing at the retired version");
        const auto relisted = pub::publish(o, two, stock, nullptr, scratch / "f3");
        check(relisted.ok() && relisted.value().serial == 4, "re-listing above the retired version works");
        // The bucket restored to serial 3 (current object and history both): only the floor can tell.
        const fs::path signed2 = bucket2 / "v1/maps/manifest.signed", serial4 = bucket2 / "v1/maps/manifests/4.signed";
        const std::vector<u8> at4 = read_file(signed2);
        write_file(signed2, read_file(bucket2 / "v1/maps/manifests/3.signed"));
        fs::remove(serial4);
        must_fail(pub::refresh(o), "PUBLISH.SERIAL_DOWN", "a bucket rolled back below the floor");
        write_file(signed2, at4);
        write_file(serial4, at4);
        const std::vector<u8> floor_bytes = read_file(o.floor_file);
        std::string forged(floor_bytes.begin(), floor_bytes.end());
        forged[forged.size() - 2] = forged[forged.size() - 2] == '0' ? '1' : '0';
        write_file(o.floor_file, std::vector<u8>(forged.begin(), forged.end()));
        must_fail(pub::refresh(o), "PUBLISH.SERIAL_REUSE", "the floor's serial with other bytes");
        write_file(o.floor_file, floor_bytes);
        const auto refreshed = pub::refresh(o);
        check(refreshed.ok() && refreshed.value().serial == 5, "the floor moves with each signed serial");
    }

    fs::remove_all(root, ec);
    std::printf("%s publish_tests: %d failure(s)\n", g_failures ? "FAIL" : "PASS", g_failures);
    return g_failures ? 1 : 0;
}
