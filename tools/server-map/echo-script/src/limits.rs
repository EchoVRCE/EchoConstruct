/// What things cost, in units of work: about 4 ns each on a PC, so that the limits mean time.
pub(crate) mod price {
    /// A step looked at.
    pub const STEP: u32 = 5;
    pub const THREAD: u32 = 5;
    /// An event handed to a script, and each start that could hear it.
    pub const EVENT: u32 = 2;
    pub const VALUE: u32 = 1;
    /// On top, for a value that isn't worked out in a row with the step's others.
    pub const VALUE_ALONE: u32 = 2;
    /// On top, for a question to the server.
    pub const ASK: u32 = 4;
    /// For each 16 players or objects a step of the server looks through.
    pub const LOOK_THROUGH: u32 = 4;
    /// Finding a variable or a function of another script.
    pub const FIND: u32 = 30;
    /// The clock is asked every 64 steps, or after as much work of the server's steps: this much counts as one step.
    pub const CLOCK: u32 = 16;
    /// A function's input or output, which may be a text to copy. Two for one unit.
    pub const PARAMS_A_UNIT: u32 = 2;
}

/// How much scripts may use (FORMAT.md, "Limits").
#[derive(Clone, Copy, Debug)]
pub struct Limits {
    /// Size of one program's text.
    pub program_bytes: usize,
    pub steps: usize,
    pub values: usize,
    pub threads: usize,
    /// Values that use each other, one behind the other.
    pub value_depth: u16,
    /// Loops and calls inside each other.
    pub nesting: u8,
    /// Scripts running in one map.
    pub scripts: usize,
    /// Memory of one running script, and of all of a map's.
    pub script_bytes: usize,
    pub map_bytes: usize,
    /// Work one script may do in one frame, and all of a map's together.
    pub script_work: u32,
    pub map_work: u32,
    /// Work of a whole map for each second. What it doesn't use it keeps, up to one second's worth, for short peaks.
    pub second_work: u32,
    /// Work of a whole map and frame for handing out players' events, on top of the rest. So players can't use up the
    /// scripts' work.
    pub player_work: u32,
    /// Events that can wait for one script, from players and from the server each.
    pub events_waiting: usize,
    /// So many frames over the limit within `fault_memory_us` stop a script. At most 16.
    pub faults: usize,
    pub fault_memory_us: i64,
    /// A script whose steps the server drops for so long is stopped. After a pause in the dropping it counts anew.
    pub flood_us: i64,
    pub flood_pause_us: i64,
    /// When scripts alone decide the end of a match, it ends after this without a winner.
    pub longest_match_us: i64,
    /// Load programs that ask for steps this server lacks. Such a step does nothing, such a question gets 0, and
    /// [`Program::missing_steps`](crate::Program::missing_steps) names them. For trying things out.
    pub allow_missing_steps: bool,
}

impl Default for Limits {
    fn default() -> Self {
        Limits {
            program_bytes: 1 << 20,
            steps: 16_384,
            values: 32_768,
            threads: 1024,
            value_depth: 64,
            nesting: 64,
            scripts: 1024,
            script_bytes: 4 << 20,
            map_bytes: 32 << 20,
            script_work: 200_000,
            map_work: 300_000,
            second_work: 18_000_000,
            player_work: 25_000,
            events_waiting: 256,
            faults: 10,
            fault_memory_us: 60_000_000,
            flood_us: 10_000_000,
            flood_pause_us: 250_000,
            longest_match_us: 3_600_000_000,
            allow_missing_steps: false,
        }
    }
}
