// tiramisu/tests/probe_xact.cs
// Offline XACT probe for Terraria's audio path. The Windows Terraria.exe
// references Microsoft.Xna.Framework.Xact 4.0.0.0 (AudioEngine, WaveBank,
// SoundBank, Cue, ...), which FNA implements in its core assembly. This
// probe runs under the embedded Mono host (tests/test_fna_xact.cpp):
//
//   1. loadteraria-style strong-named references to Framework, Graphics,
//      Game and Xact, and prove every XACT type forwards to the FNA core;
//   2. synthesize a minimal but real XACT engine (.xgs), wave bank (.xwb)
//      and sound bank (.xsb) in the XACT 4.0 on-disk layout;
//   3. construct AudioEngine/WaveBank/SoundBank/Cue through the forwarded
//      XACT types, play the cue, and wait for the FAudio mixer thread to
//      run it to the end (state transitions prove playback, not just a
//      successful file parse).
//
// Exit 0 = every check passed; exit 1 = any failure (named on stdout).
using System;
using System.Collections.Generic;
using System.IO;
using System.Reflection;
using System.Text;
using System.Threading;
using Microsoft.Xna.Framework.Audio;

class ProbeXact
{
	const string Pkt = "842cf8be1de50553";
	const string XactAsm = "Microsoft.Xna.Framework.Xact";

	static int failures = 0;
	static int checks = 0;

	static void Check(bool cond, string name)
	{
		checks += 1;
		if (cond)
		{
			Console.WriteLine("CHECK-OK " + name);
		}
		else
		{
			failures += 1;
			Console.WriteLine("CHECK-FAIL " + name);
		}
	}

	static string FullName(string typeName, string asmName)
	{
		return typeName + ", " + asmName +
			", Version=4.0.0.0, Culture=neutral, PublicKeyToken=" + Pkt;
	}

	static string AssemblyName(string asmName)
	{
		return asmName +
			", Version=4.0.0.0, Culture=neutral, PublicKeyToken=" + Pkt;
	}

	// ---- tiny little-endian writer (the XACT banks are little-endian) ----
	class W
	{
		MemoryStream s = new MemoryStream();

		public int Length { get { return (int) s.Length; } }

		public void U8(byte v) { s.WriteByte(v); }

		public void U16(ushort v)
		{
			s.WriteByte((byte) v);
			s.WriteByte((byte) (v >> 8));
		}

		public void S16(short v) { U16((ushort) v); }

		public void U32(uint v)
		{
			s.WriteByte((byte) v);
			s.WriteByte((byte) (v >> 8));
			s.WriteByte((byte) (v >> 16));
			s.WriteByte((byte) (v >> 24));
		}

		public void U64(ulong v)
		{
			U32((uint) v);
			U32((uint) (v >> 32));
		}

		public void Bytes(byte[] b) { s.Write(b, 0, b.Length); }

		public void Name64(string name)
		{
			byte[] b = Encoding.ASCII.GetBytes(name);
			if (b.Length >= 64)
			{
				throw new InvalidOperationException("name too long: " + name);
			}
			s.Write(b, 0, b.Length);
			for (int i = b.Length; i < 64; i += 1)
			{
				s.WriteByte(0);
			}
		}

		public void PadTo(int n)
		{
			while (s.Length < n)
			{
				s.WriteByte(0);
			}
		}

		public byte[] ToArray() { return s.ToArray(); }
	}

	// A global settings file with one visible category ("Default"). FNA's
	// parser reads tool 42 / content 46 (XACT 4.0); zero variables/RPCs/DSP.
	static byte[] MakeGlobalSettings()
	{
		int catOff = 80;
		int nameIdxOff = 90;
		int nameOff = 96;
		W w = new W();
		w.Bytes(Encoding.ASCII.GetBytes("XGSF"));
		w.U16(46);      // content version
		w.U16(42);      // tool version
		w.U16(0);
		w.U64(0);       // last modified
		w.U8(3);        // XACT version: Windows
		w.U16(1);       // category count
		w.U16(0);       // variables
		w.U16(0);       // blob 1
		w.U16(0);       // blob 2
		w.U16(0);       // RPCs
		w.U16(0);       // DSP presets
		w.U16(0);       // DSP parameters
		w.U32((uint) catOff);
		w.U32(0);
		w.U32(0);
		w.U32((uint) nameIdxOff);
		w.U32(0);
		w.U32(0);
		w.U32((uint) nameOff);
		w.U32(0);
		w.U32(0);
		w.U32(0);
		w.U32(0);
		w.PadTo(catOff);
		w.U8(255);      // instance limit
		w.U16(0);       // fade in ms
		w.U16(0);       // fade out ms
		w.U8(0);        // max instance behavior
		w.U16(0xFFFF);  // parent category
		w.U8(180);      // volume byte ~0 dB
		w.U8(1);        // visibility
		w.U32((uint) nameOff);
		w.U16(0xFF);
		w.Bytes(Encoding.ASCII.GetBytes("Default\0"));
		if (w.Length != 104)
		{
			throw new InvalidOperationException("xgs size " + w.Length);
		}
		return w.ToArray();
	}

	const int WaveRate = 44100;
	const int WaveSamples = 44100;  // one second, so playback is observable

	static uint WaveFormat()
	{
		uint fmt = 0;                 // PCM tag
		fmt |= 1u << 2;               // mono
		fmt |= (uint) WaveRate << 5;  // samples per second
		fmt |= 2u << 23;              // block align (16-bit mono)
		fmt |= 1u << 31;              // 16-bit
		return fmt;
	}

	// One in-memory PCM wave bank entry, no flags (no names/compact/seek).
	static byte[] MakeWaveBank()
	{
		int bankOff = 64;
		int metaOff = bankOff + 96;
		int waveOff = metaOff + 24;
		uint fmt = WaveFormat();
		int waveBytes = WaveSamples * 2;

		W w = new W();
		w.U32(0x444E4257);  // 'WBND'
		w.U32(46);          // content version
		w.U32(44);          // header version
		w.U32((uint) bankOff); w.U32(96);
		w.U32((uint) metaOff); w.U32(24);
		w.U32(0); w.U32(0); // seek tables
		w.U32(0); w.U32(0); // entry names
		w.U32((uint) waveOff); w.U32((uint) waveBytes);
		if (w.Length != 52)
		{
			throw new InvalidOperationException("xwb header size " + w.Length);
		}
		w.PadTo(bankOff);
		w.U32(0);           // flags: in-memory
		w.U32(1);           // one entry
		w.Name64("TerrariaWaveBank");
		w.U32(24);          // metadata element size
		w.U32(64);          // entry name element size (unused)
		w.U32(1);           // alignment (unused)
		w.U32(fmt);         // compact format (unused)
		w.U64(0);           // build time
		if (w.Length != metaOff)
		{
			throw new InvalidOperationException("xwb bank data size");
		}
		w.U32((uint) WaveSamples << 4);  // flags 0, duration
		w.U32(fmt);
		w.U32(0); w.U32((uint) waveBytes);  // play region
		w.U32(0); w.U32(0);                 // loop region
		w.PadTo(waveOff);
		for (int i = 0; i < WaveSamples; i += 1)
		{
			double t = (double) i / WaveRate;
			w.S16((short) (Math.Sin(2.0 * Math.PI * 440.0 * t) * 12000.0));
		}
		return w.ToArray();
	}

	// One simple cue ("Play") with one simple sound referencing wave 0 of
	// the single wave bank. Layout follows FACT_INTERNAL_ParseSoundBank.
	static byte[] MakeSoundBank()
	{
		int wbNameOff = 138;
		int cueNameIdxOff = wbNameOff + 64;   // 202
		int cueNameOff = cueNameIdxOff + 6;   // 208
		int soundOff = cueNameOff + 5;        // 213 -> pad to 214
		int cueOff = soundOff + 12;           // 226

		W w = new W();
		w.Bytes(Encoding.ASCII.GetBytes("SDBK"));
		w.U16(46);      // content version
		w.U16(43);      // tool version
		w.U16(0);       // CRC (unused)
		w.U64(0);       // last modified (unused)
		w.U8(1);        // platform: Windows
		w.U16(1);       // simple cue count
		w.U16(0);       // complex cue count
		w.U16(0);       // unknown
		w.U16(0);       // total align
		w.U8(1);        // wave bank count
		w.U16(1);       // sound count
		w.U16(0);       // cue name length (unused)
		w.U16(0);       // unknown
		w.U32((uint) cueOff);
		w.U32(0);       // complex cue offset
		w.U32((uint) cueNameIdxOff);
		w.U32(0);       // unknown
		w.U32(0);       // variation offset
		w.U32(0);       // transition offset
		w.U32((uint) wbNameOff);
		w.U32(0);       // cue hash offset
		w.U32((uint) cueNameIdxOff);
		w.U32((uint) soundOff);
		w.Name64("TerrariaSoundBank");
		if (w.Length != wbNameOff)
		{
			throw new InvalidOperationException("xsb header size " + w.Length);
		}
		w.Name64("TerrariaWaveBank");
		w.U32((uint) cueNameOff);  // index entry: name offset
		w.U16(0xFF);               // unknown
		w.Bytes(Encoding.ASCII.GetBytes("Play\0"));
		w.PadTo(soundOff);
		w.U8(0);                   // simple sound flags
		w.U16(0);                  // category index 0 ("Default")
		w.U8(180);                 // volume byte ~0 dB
		w.S16(0);                  // pitch
		w.U8(0);                   // priority
		w.U16(0);                  // unused length
		w.U16(0);                  // wave index
		w.U8(0);                   // wave bank index
		w.PadTo(cueOff);
		w.U8(0x04);                // CUE_FLAG_SINGLE_SOUND
		w.U32((uint) soundOff);    // sound code
		return w.ToArray();
	}

	static void CheckAssemblyBinding()
	{
		string[] assemblies =
		{
			"Microsoft.Xna.Framework",
			"Microsoft.Xna.Framework.Graphics",
			"Microsoft.Xna.Framework.Game",
			XactAsm,
		};
		foreach (string name in assemblies)
		{
			try
			{
				Assembly a = Assembly.Load(AssemblyName(name));
				Check(a.GetName().Name == name, "bind-" + name);
				Check(a.GetName().Version == new Version(4, 0, 0, 0),
					"bind-version-" + name);
			}
			catch (Exception e)
			{
				Check(false, "bind-" + name + " (" + e.GetType().Name + ")");
			}
		}

		string[] xactTypes =
		{
			"Microsoft.Xna.Framework.Audio.RendererDetail",
			"Microsoft.Xna.Framework.Audio.Cue",
			"Microsoft.Xna.Framework.Audio.AudioStopOptions",
			"Microsoft.Xna.Framework.Audio.SoundBank",
			"Microsoft.Xna.Framework.Audio.WaveBank",
			"Microsoft.Xna.Framework.Audio.AudioCategory",
			"Microsoft.Xna.Framework.Audio.AudioEngine",
		};
		foreach (string name in xactTypes)
		{
			string simple = name.Substring(name.LastIndexOf('.') + 1);
			Type t = Type.GetType(FullName(name, XactAsm));
			Check(t != null, "xact-forward-" + simple);
			Check(t != null &&
				t.Assembly.GetName().Name == "Microsoft.Xna.Framework",
				"xact-core-" + simple);
		}

		// Compile-time references through the Graphics/Game forwarders:
		// the fixture itself is linked against all four assemblies, the
		// same set Terraria's Windows exe carries.
		Check(typeof(Microsoft.Xna.Framework.Game).Assembly.GetName().Name ==
			"Microsoft.Xna.Framework", "forward-game-type");
		Check(typeof(Microsoft.Xna.Framework.Graphics.GraphicsDevice)
			.Assembly.GetName().Name == "Microsoft.Xna.Framework",
			"forward-graphics-type");
	}

	static int RunPlayback()
	{
		string dir = Path.Combine(
			Path.GetTempPath(),
			"tiramisu-xact-" + Guid.NewGuid().ToString("N"));
		Directory.CreateDirectory(dir);
		string xgs = Path.Combine(dir, "engine.xgs");
		string xwb = Path.Combine(dir, "wavebank.xwb");
		string xsb = Path.Combine(dir, "soundbank.xsb");
		File.WriteAllBytes(xgs, MakeGlobalSettings());
		File.WriteAllBytes(xwb, MakeWaveBank());
		File.WriteAllBytes(xsb, MakeSoundBank());

		AudioEngine engine = null;
		WaveBank waveBank = null;
		SoundBank soundBank = null;
		Cue cue = null;
		try
		{
			engine = new AudioEngine(xgs);
			Check(!engine.IsDisposed, "xact-engine-created");
			Check(engine.RendererDetails.Count > 0, "xact-renderers");
			AudioCategory category = engine.GetCategory("Default");
			Check(category.Name == "Default", "xact-category-default");

			waveBank = new WaveBank(engine, xwb);
			Check(!waveBank.IsDisposed, "xact-wavebank-loaded");

			soundBank = new SoundBank(engine, xsb);
			Check(!soundBank.IsDisposed, "xact-soundbank-loaded");

			cue = soundBank.GetCue("Play");
			Check(cue != null && !cue.IsDisposed, "xact-cue-created");
			Check(cue.IsPrepared, "xact-cue-prepared");

			cue.Play();
			Thread.Sleep(100);
			Check(cue.IsPlaying, "xact-cue-playing");

			bool stopped = false;
			for (int i = 0; i < 100; i += 1)
			{
				if (cue.IsStopped)
				{
					stopped = true;
					break;
				}
				Thread.Sleep(50);
			}
			Check(stopped, "xact-cue-played-to-end");

			cue.Stop(AudioStopOptions.Immediate);
			Check(cue.IsStopped, "xact-cue-stopped");
			cue.Dispose();
			Check(cue.IsDisposed, "xact-cue-disposed");
			cue = null;
		}
		catch (Exception e)
		{
			Check(false, "xact-exception " + e.GetType().Name + ": " +
				e.Message);
		}
		finally
		{
			if (cue != null)
			{
				try { cue.Dispose(); } catch { }
			}
			if (soundBank != null)
			{
				try { soundBank.Dispose(); } catch { }
			}
			if (waveBank != null)
			{
				try { waveBank.Dispose(); } catch { }
			}
			if (engine != null)
			{
				try { engine.Dispose(); } catch { }
			}
			try { Directory.Delete(dir, true); } catch { }
		}
		return failures;
	}

	static int Main()
	{
		Console.WriteLine("PROBE XACT start");
		CheckAssemblyBinding();
		RunPlayback();
		Console.WriteLine("PROBE " + (checks - failures) + "/" + checks +
			" checks passed, failures=" + failures);
		if (failures == 0)
		{
			Console.WriteLine("XACT-OK");
			return 0;
		}
		Console.WriteLine("XACT-FAIL");
		return 1;
	}
}
