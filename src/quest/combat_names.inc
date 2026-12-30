// What a combat map on Quest needs to know by name. Sources, read 2026-12-24; names only, nothing copied:
//   roster   registry/level_roster.tsv of this repository (the PC game's own levels and their parents)
//   ER       EVR-Runtime 8a9cb41, runtime/src/menu/match_type.h:50-53 (mode of each map) and
//            runtime/quest/features/combat/link_rules.h:61-68 (each map also under <name>_lowspec)
//   ER sets  EVR-Runtime 8a9cb41, runtime/tools/quest_packs/quest_sets.py:18
//   EC       EchoCombat 7e37e03, the files below data/extract named after the level
#ifdef ECHO_COMBAT_LEVEL
ECHO_COMBAT_LEVEL("mpl_combat_dyson", CapturePoint)               // ER, roster
ECHO_COMBAT_LEVEL("mpl_combat_combustion", CapturePoint)          // ER, roster
ECHO_COMBAT_LEVEL("mpl_combat_fission", Payload)                  // ER, roster
ECHO_COMBAT_LEVEL("mpl_combat_gauss", Payload)                    // ER ("surge"), roster
ECHO_COMBAT_LEVEL("mpl_combat_war_room", WarRoom)                 // roster: parent of the four maps
ECHO_COMBAT_LEVEL("mpl_lobby_b_combat", LobbyWing)                // ER sets, roster
ECHO_COMBAT_LEVEL("mpl_combat_celebration_room_blue", Part)       // roster
ECHO_COMBAT_LEVEL("mpl_combat_celebration_room_orange", Part)     // roster
ECHO_COMBAT_LEVEL("mpl_combat_fission_cargobay", Part)            // roster: child of mpl_combat_fission
ECHO_COMBAT_LEVEL("mpl_combat_fission_climax", Part)              // roster: child of mpl_combat_fission
ECHO_COMBAT_LEVEL("mpl_combat_fission_pantheon", Part)            // roster: child of mpl_combat_fission
ECHO_COMBAT_LEVEL("mpl_combat_fission_prologue", Part)            // roster: child of mpl_combat_fission
ECHO_COMBAT_LEVEL("mpl_combat_gauss_section01a", Part)            // roster: child of mpl_combat_gauss
ECHO_COMBAT_LEVEL("mpl_combat_gauss_section01b", Part)            // roster: child of mpl_combat_gauss
ECHO_COMBAT_LEVEL("mpl_combat_gauss_section02", Part)             // roster: child of mpl_combat_gauss
ECHO_COMBAT_LEVEL("mpl_combat_gauss_section03", Part)             // roster: child of mpl_combat_gauss
#endif

// The level tables EchoCombat changes on PC; its Quest pack is taken to change the same ones.
#ifdef ECHO_COMBAT_TABLE
ECHO_COMBAT_TABLE("CActorDataResource")              // EC: the four maps
ECHO_COMBAT_TABLE("CBoundingSphereCR")               // EC: the four maps
ECHO_COMBAT_TABLE("CCanvasUICR")                     // EC: the four maps
ECHO_COMBAT_TABLE("CComponentLODCR")                 // EC: the four maps
ECHO_COMBAT_TABLE("CComponentSpaceResource")         // EC: Dyson
ECHO_COMBAT_TABLE("CFrustumCullCR")                  // EC: the four maps
ECHO_COMBAT_TABLE("CInstanceModelCR")                // EC: the four maps
ECHO_COMBAT_TABLE("CModelCR")                        // EC: the four maps, the wing
ECHO_COMBAT_TABLE("COcclusionCullCR")                // EC: the four maps
ECHO_COMBAT_TABLE("CParticleEffectCR")               // EC: the four maps, the wing
ECHO_COMBAT_TABLE("CR15ButtonInteractCR")            // EC: the four maps
ECHO_COMBAT_TABLE("CR15DampenerCR")                  // EC: the four maps, the wing
ECHO_COMBAT_TABLE("CR15NetBulletCR")                 // EC: the four maps, the wing
ECHO_COMBAT_TABLE("CR15NetDamageableCR")             // EC: the four maps, the wing
ECHO_COMBAT_TABLE("CR15NetExplosionCR")              // EC: the four maps, the wing
ECHO_COMBAT_TABLE("CR15NetGunCR")                    // EC: the four maps, the wing
ECHO_COMBAT_TABLE("CR15NetIdCR")                     // EC: Dyson
ECHO_COMBAT_TABLE("CR15NetMagazineCR")               // EC: the four maps, the wing
ECHO_COMBAT_TABLE("CR15NetVarCR")                    // EC: Dyson
ECHO_COMBAT_TABLE("CR15ParentedConstraintCR")        // EC: the four maps, the wing
ECHO_COMBAT_TABLE("CR15RigidAttachConstraintCR")     // EC: the four maps, the wing
ECHO_COMBAT_TABLE("CScriptCR")                       // EC: the four maps, the wing
ECHO_COMBAT_TABLE("CTextureOverrideCR")              // EC: the four maps
ECHO_COMBAT_TABLE("CTextureStreamingCR")             // EC: the four maps, the wing
ECHO_COMBAT_TABLE("CTransformCR")                    // EC: the four maps, the wing
ECHO_COMBAT_TABLE("carchiveresource")                // EC: the four maps, the wing
#endif
