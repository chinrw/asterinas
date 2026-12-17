// SPDX-License-Identifier: MPL-2.0

use std::path::PathBuf;

use crate::arch::Arch;

mod action;
pub use action::*;
mod boot;
pub use boot::*;
mod grub;
pub use grub::*;
mod qemu;
pub use qemu::*;

/// All the configurable fields within a scheme.
#[derive(Clone, Debug, Default, Deserialize, Eq, PartialEq, Serialize)]
pub struct Scheme {
    /// The working directory.
    ///
    /// The user is not allowed to set this field. However,
    /// the manifest loader set this and all actions such
    /// as running, testing, and building will use this field.
    pub work_dir: Option<PathBuf>,
    #[serde(default)]
    pub supported_archs: Vec<Arch>,
    /// The boot configs.
    ///
    /// Building, running, and testing would consult on these configs.
    pub boot: Option<BootScheme>,
    /// The GRUB configs.
    ///
    /// Building, running, and testing would consult on these configs.
    pub grub: Option<GrubScheme>,
    /// The QEMU configs.
    ///
    /// Building, running, and testing would consult on these configs.
    pub qemu: Option<QemuScheme>,
    /// Other build configs.
    ///
    /// Building, running, and testing would consult on these configs.
    pub build: Option<BuildScheme>,
    /// Running specific configs.
    ///
    /// These values, if exists, overrides global boot/GRUB/QEMU/build configs.
    pub run: Option<ActionScheme>,
    /// Testing specific configs.
    ///
    /// These values, if exists, overrides global boot/GRUB/QEMU/build configs.
    pub test: Option<ActionScheme>,
}

macro_rules! inherit_optional {
    ($from:ident, $to:ident, .$field:ident) => {
        if let Some(ref mut to_field) = $to.$field {
            if let Some(from_field) = &$from.$field {
                to_field.inherit(from_field);
            }
        } else {
            $to.$field = $from.$field.clone();
        }
    };
}
use inherit_optional;

impl Scheme {
    pub fn empty() -> Self {
        Scheme {
            work_dir: None,
            supported_archs: vec![],
            boot: None,
            grub: None,
            qemu: None,
            build: None,
            run: None,
            test: None,
        }
    }

    pub fn inherit(&mut self, from: &Self) {
        // Supported archs are not inherited
        inherit_optional!(from, self, .boot);
        inherit_optional!(from, self, .grub);
        inherit_optional!(from, self, .build);
        inherit_optional!(from, self, .run);
        inherit_optional!(from, self, .test);
        inherit_optional!(from, self, .qemu);
        self.work_dir.clone_from(&from.work_dir);
    }

    /// Produces a scheme in which `run` and `test` action settings inherit
    /// from the default settings in the provided scheme.
    pub fn run_and_test_inherit_from_global(&mut self) {
        let defaults = ActionScheme {
            boot: self.boot.clone(),
            grub: self.grub.clone(),
            qemu: self.qemu.clone(),
            build: self.build.clone(),
        };
        self.run.get_or_insert_default().inherit(&defaults);
        self.test.get_or_insert_default().inherit(&defaults);
    }
}
