#pragma once

// Script DLLs inside older maps that we looked at (not line by line) and accept, by the SHA-256 of the whole DLL. This
// keeps known published maps alive until their makers export them again; it is not a way to sign new ones. A map loads
// only when every DLL in it is listed.

#include <span>
#include <string_view>

namespace echo::maploader {

struct ReviewedDll {
    std::string_view sha256;   // 64 lowercase hex digits
    std::string_view map;      // whose script it is, for the reader of this list
};

inline constexpr ReviewedDll kReviewedDllRows[]{
    // The Christmas lobby of 2026: xmas.kfclvl, level mpl_lobby_b2.
    {"1222fca9c5bac5a661d9717a882d56efa474e29c4fe80e4bee5ce7ca6d4be091", "xmas 0116d1062743cb8e"},
    {"22e0fdeb5bdb72b873ef44dd6ff692c8f3c2b99e19c99fcc9389816167d8ddd5", "xmas 067d7f39b0c7482a"},
    {"4abab9bf0850b0ed863ebc03048390c55edf35f8cba1e9411a7494fab52ed5fe", "xmas 095caff0cc95160c"},
    {"3518ef699454f0792ef6bbe5050398bb58ab1ae0492aa74c42b37ed86ffa1779", "xmas 1717520d454f96e7"},
    {"6a5b3732c92f86a155b806005a69647a261931326d2c40de4fd404e0ee440d3c", "xmas 2ce56698d75936bc"},
    {"f6cc5c4e74317e85d57de48e1529a8f1825c83800dcc7fb560e4b9a92b5e887b", "xmas 3bac6f7cd08e5998"},
    {"e337ba7110778dbf02c059dfa15332e6a1fceaa04220e428ea93e02e035381d5", "xmas 45b49ed3de23cddd"},
    {"e7963bbbe3000d6cf155a33844f0d9c10299cc685f78744069d4f3eca8b3e262", "xmas 48ae7c6fb1375182"},
    {"510f88f274f2e88e3cca7c6ecf2ddb45c2d195a499351a42cc2b5bb1ca5b212b", "xmas 65748a0aff5daf83"},
    {"ce63bba17406eedfba968e5ce9e54a2b737696925579759584f1e055c72761ee", "xmas 7020a3830f306a25"},
    {"e0b447b1beca74419652cd7a9b295072324447f5152c0bfe53f7c508f2ee24f3", "xmas 8af13004a97ce83a"},
    {"16b357bc2fcb79e4c7fc63e7551c2f8a1786cc82cf733760e22cae0878beeba2", "xmas 8e23e03db27c66b9"},
    {"5b62d3585483c87cfec7edcdc04f7f02304e50a2ccb76d9827bacd382fc8fba6", "xmas 9435dac4d519b449"},
    {"8355044f02325d23dff9518c09f0f139fb37c14f700b01824c9bcad11b81c179", "xmas a01086fe232040f6"},
    {"36ef32a9a1eeee06d748a6b600ba429891cf529e7269e258e7790c042180c080", "xmas bed3d34da5bd10e6"},
    {"e5fdf5cd10505e45001dc07d85be75466699bc379cdc68d8eaa5ca15d49e4bb4", "xmas da6485f96b3c9ac4"},
    {"2b14ee5bcf2a5c528962dd4880b070b5b296c943a639965bdedbd2eef9270a2e", "xmas f223af9d3c18c34e"},
    {"bb695c3b4bde76d3ce8530ecc52668b3c5bac95af2001c91e5545e91ec339d16", "xmas fddb5fb5a78f30fe"},
};
inline constexpr std::span<const ReviewedDll> kReviewedDlls{kReviewedDllRows};

}  // namespace echo::maploader
