// SPDX-License-Identifier: MIT
//! Safe wrapper of the few libasound calls the engine makes: the same calls as
//! the C platform layer, so that both programs measure the same thing.

use alsa_sys as sys;
use core::ffi::{CStr, c_int};
use core::ptr;
use std::ffi::CString;
use std::fmt;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Error(pub c_int);

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        // SAFETY: snd_strerror returns a static string
        let s = unsafe { CStr::from_ptr(sys::snd_strerror(self.0)) };
        f.write_str(&s.to_string_lossy())
    }
}

pub type Result<T> = core::result::Result<T, Error>;

fn check(r: c_int) -> Result<()> {
    if r < 0 { Err(Error(r)) } else { Ok(()) }
}

fn frames(r: sys::snd_pcm_sframes_t) -> Result<usize> {
    if r < 0 { Err(Error(r as c_int)) } else { Ok(r as usize) }
}

pub struct Pcm {
    handle: *mut sys::snd_pcm_t,
    channels: usize,
}

// The handle is used by one thread at a time
unsafe impl Send for Pcm {}

pub struct Config {
    pub rate: u32,
    pub channels: u32,
    pub period: usize,
    pub periods: usize,
}

impl Pcm {
    pub fn open(device: &str, capture: bool) -> Result<Pcm> {
        let name = CString::new(device).map_err(|_| Error(-libc::EINVAL))?;
        let mut handle = ptr::null_mut();
        let stream = if capture { sys::SND_PCM_STREAM_CAPTURE } else { sys::SND_PCM_STREAM_PLAYBACK };
        // SAFETY: valid name and output pointer
        check(unsafe { sys::snd_pcm_open(&mut handle, name.as_ptr(), stream, 0) })?;
        Ok(Pcm { handle, channels: 0 })
    }

    /// Interleaved S32_LE, the given period and buffer, streams started by the
    /// link and never stopped; the playback plays silence where nothing was written.
    pub fn setup(&mut self, c: &Config) -> Result<()> {
        let buffer = (c.period * c.periods) as sys::snd_pcm_uframes_t;
        let pcm = self.handle;
        let mut hw = ptr::null_mut();
        let mut sw = ptr::null_mut();
        // SAFETY: the parameter structures are allocated here and freed below,
        // the handle is open.
        unsafe {
            check(sys::snd_pcm_hw_params_malloc(&mut hw))?;
            let r = (|| {
                check(sys::snd_pcm_hw_params_any(pcm, hw))?;
                check(sys::snd_pcm_hw_params_set_access(pcm, hw, sys::SND_PCM_ACCESS_RW_INTERLEAVED))?;
                check(sys::snd_pcm_hw_params_set_format(pcm, hw, sys::SND_PCM_FORMAT_S32_LE))?;
                check(sys::snd_pcm_hw_params_set_channels(pcm, hw, c.channels))?;
                check(sys::snd_pcm_hw_params_set_rate(pcm, hw, c.rate, 0))?;
                check(sys::snd_pcm_hw_params_set_period_size(pcm, hw, c.period as _, 0))?;
                check(sys::snd_pcm_hw_params_set_buffer_size(pcm, hw, buffer))?;
                check(sys::snd_pcm_hw_params(pcm, hw))
            })();
            sys::snd_pcm_hw_params_free(hw);
            r?;

            check(sys::snd_pcm_sw_params_malloc(&mut sw))?;
            let r = (|| {
                let mut boundary = 0;
                check(sys::snd_pcm_sw_params_current(pcm, sw))?;
                check(sys::snd_pcm_sw_params_set_avail_min(pcm, sw, c.period as _))?;
                check(sys::snd_pcm_sw_params_set_start_threshold(pcm, sw, buffer * 2))?;
                check(sys::snd_pcm_sw_params_get_boundary(sw, &mut boundary))?;
                check(sys::snd_pcm_sw_params_set_stop_threshold(pcm, sw, boundary))?;
                if sys::snd_pcm_stream(pcm) == sys::SND_PCM_STREAM_PLAYBACK {
                    check(sys::snd_pcm_sw_params_set_silence_threshold(pcm, sw, 0))?;
                    check(sys::snd_pcm_sw_params_set_silence_size(pcm, sw, boundary))?;
                }
                check(sys::snd_pcm_sw_params(pcm, sw))
            })();
            sys::snd_pcm_sw_params_free(sw);
            r?;
        }
        self.channels = c.channels as usize;
        Ok(())
    }

    pub fn prepare(&self) -> Result<()> {
        // SAFETY: open handle (also below)
        check(unsafe { sys::snd_pcm_prepare(self.handle) })
    }

    pub fn drop_frames(&self) {
        unsafe { sys::snd_pcm_drop(self.handle) };
    }

    pub fn link(&self, other: &Pcm) -> Result<()> {
        check(unsafe { sys::snd_pcm_link(self.handle, other.handle) })
    }

    pub fn unlink(&self) {
        unsafe { sys::snd_pcm_unlink(self.handle) };
    }

    pub fn start(&self) -> Result<()> {
        check(unsafe { sys::snd_pcm_start(self.handle) })
    }

    pub fn avail_update(&self) -> Result<usize> {
        frames(unsafe { sys::snd_pcm_avail_update(self.handle) })
    }

    pub fn forward(&self, n: usize) -> Result<usize> {
        frames(unsafe { sys::snd_pcm_forward(self.handle, n as _) })
    }

    /// Frames read: buf holds whole frames
    pub fn readi(&self, buf: &mut [i32]) -> Result<usize> {
        let n = buf.len() / self.channels;
        // SAFETY: buf holds n frames of 'channels' S32 samples
        frames(unsafe { sys::snd_pcm_readi(self.handle, buf.as_mut_ptr().cast(), n as _) })
    }

    pub fn writei(&self, buf: &[i32]) -> Result<usize> {
        let n = buf.len() / self.channels;
        frames(unsafe { sys::snd_pcm_writei(self.handle, buf.as_ptr().cast(), n as _) })
    }
}

impl Drop for Pcm {
    fn drop(&mut self) {
        unsafe { sys::snd_pcm_close(self.handle) };
    }
}
