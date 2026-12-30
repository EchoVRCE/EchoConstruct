//! The wall between a stranger's map and the player's device: reads a script program (docs/formats/client_script.md) and
//! hands it to the loader's host only when it keeps every rule there. The host doesn't look again.

pub mod border;
pub mod check;
mod code;
pub mod program;
mod provenance;
pub mod read;
mod refuse;
pub mod step_list;

use std::sync::OnceLock;

pub use check::Limits;
pub use program::Checked;
pub use refuse::Refused;
use step_list::StepList;

/// The list this library was built with.
pub fn built_in_steps() -> &'static StepList {
    static LIST: OnceLock<StepList> = OnceLock::new();
    // build.rs has read the same texts; without a list every step would be refused.
    LIST.get_or_init(|| {
        StepList::parse(include_str!(concat!(env!("OUT_DIR"), "/client_steps.tsv")))
            .and_then(|list| list.with_calls(include_str!(concat!(env!("OUT_DIR"), "/client_calls.tsv"))))
            .unwrap_or_default()
    })
}

pub fn open(file: &[u8], limits: &Limits) -> Result<Checked, Refused> {
    open_with(file, limits, built_in_steps())
}

pub fn open_with(file: &[u8], limits: &Limits, list: &StepList) -> Result<Checked, Refused> {
    let mut program = read::read(file)?;
    check::check(&mut program, list, limits)?;
    Checked::new(program)
}
