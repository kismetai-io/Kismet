//! The editor lifecycle as a pure state machine. Everything that touches a
//! process, a file or the clock lives elsewhere, so every rule here has a test.

use serde::{Deserialize, Serialize};
use std::fmt;

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub enum State {
    /// No editor process for this project.
    Down,
    /// UBT is running. No editor may run: it would hold the module DLLs.
    Building,
    /// An editor process exists and its health route has not succeeded yet.
    Launching,
    /// The health route succeeded.
    Ready,
    /// The editor exited without being asked to.
    Crashed,
}

impl fmt::Display for State {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        fmt::Debug::fmt(self, f)
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Event {
    BuildStarted,
    /// The build ended, with or without errors, or its supervisor died.
    BuildEnded,
    LaunchStarted,
    /// An editor someone else started was found.
    Adopted,
    HealthOk,
    ExitedClean,
    ExitedUnexpectedly,
    /// A new command accepts that the last editor crashed.
    CrashAcknowledged,
}

#[derive(Debug, PartialEq, Eq)]
pub struct Illegal {
    pub state: State,
    pub event: Event,
}

impl fmt::Display for Illegal {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        write!(f, "{:?} is not possible while the editor is {}", self.event, self.state)
    }
}
impl std::error::Error for Illegal {}

pub fn next(state: State, event: Event) -> Result<State, Illegal> {
    use {Event::*, State::*};
    Ok(match (state, event) {
        (Down, BuildStarted) => Building,
        (Building, BuildEnded) => Down,
        (Down, LaunchStarted | Adopted) => Launching,
        (Launching, HealthOk) => Ready,
        (Launching | Ready, ExitedClean) => Down,
        (Launching | Ready, ExitedUnexpectedly) => Crashed,
        (Crashed, CrashAcknowledged) => Down,
        _ => return Err(Illegal { state, event }),
    })
}

/// What an editor exit means. The plugin deletes its lockfile when it shuts
/// down, so a lockfile left behind means the editor never got that far.
///
/// * Killed from Task Manager: code 1, lockfile left.
/// * The user closed the window: code 0, lockfile gone. Not a crash.
/// * A crash while quitting: the quit was requested, but the code is not 0.
pub fn classify_exit(exit_code: u32, quit_requested: bool, lockfile_left: bool) -> Event {
    if exit_code == 0 && (quit_requested || !lockfile_left) {
        Event::ExitedClean
    } else {
        Event::ExitedUnexpectedly
    }
}

#[cfg(test)]
mod tests {
    use super::{Event::*, State::*, *};

    const STATES: [State; 5] = [Down, Building, Launching, Ready, Crashed];
    const EVENTS: [Event; 8] = [
        BuildStarted, BuildEnded, LaunchStarted, Adopted, HealthOk, ExitedClean, ExitedUnexpectedly, CrashAcknowledged,
    ];

    fn run(start: State, events: &[Event]) -> State {
        events.iter().fold(start, |s, e| next(s, *e).unwrap())
    }

    #[test]
    fn a_restart_goes_through_every_working_state() {
        assert_eq!(run(Ready, &[ExitedClean]), Down);
        assert_eq!(run(Down, &[BuildStarted]), Building);
        assert_eq!(run(Building, &[BuildEnded, LaunchStarted]), Launching);
        assert_eq!(run(Launching, &[HealthOk]), Ready);
    }

    #[test]
    fn a_build_needs_the_editor_gone() {
        for state in STATES {
            assert_eq!(next(state, BuildStarted).is_ok(), state == Down, "{state}");
        }
    }

    #[test]
    fn nothing_launches_during_a_build_or_beside_an_editor() {
        for state in [Building, Launching, Ready] {
            assert!(next(state, LaunchStarted).is_err(), "{state}");
            assert!(next(state, Adopted).is_err(), "{state}");
        }
    }

    #[test]
    fn a_crash_is_seen_while_launching_and_while_ready_only() {
        for state in STATES {
            let crashed = next(state, ExitedUnexpectedly) == Ok(Crashed);
            assert_eq!(crashed, matches!(state, Launching | Ready), "{state}");
        }
    }

    #[test]
    fn crashed_is_left_only_by_acknowledging_it() {
        for event in EVENTS {
            assert_eq!(next(Crashed, event).is_ok(), event == CrashAcknowledged, "{event:?}");
        }
    }

    #[test]
    fn an_illegal_event_names_both_sides() {
        let text = next(Ready, BuildStarted).unwrap_err().to_string();
        assert!(text.contains("BuildStarted") && text.contains("Ready"), "{text}");
    }

    #[test]
    fn exit_classification() {
        assert_eq!(classify_exit(0, true, false), ExitedClean, "kismet quit");
        assert_eq!(classify_exit(0, true, true), ExitedClean, "quit, lockfile removal lost");
        assert_eq!(classify_exit(0, false, false), ExitedClean, "user closed the window");
        assert_eq!(classify_exit(1, false, true), ExitedUnexpectedly, "Task Manager");
        assert_eq!(classify_exit(0, false, true), ExitedUnexpectedly, "vanished without shutting down");
        assert_eq!(classify_exit(3, true, false), ExitedUnexpectedly, "crashed while quitting");
    }
}
