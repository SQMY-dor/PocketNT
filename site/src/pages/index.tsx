import React from 'react';
import Head from '@docusaurus/Head';
import Link from '@docusaurus/Link';
import Layout from '@theme/Layout';
import Video from '@site/src/components/Video';
import styles from './index.module.css';

const github = 'https://github.com/everettjf/PocketNT';

function Picture({name, alt, children}: {name: string; alt: string; children: React.ReactNode}) {
  return (
    <figure className={styles.figure}>
      <a href={`/images/${name}.jpg`} target="_blank">
        <img loading="lazy" src={`/images/${name}.jpg`} width={1600} height={717} alt={alt} />
      </a>
      <figcaption>{children}</figcaption>
    </figure>
  );
}

export default function Home() {
  return (
    <Layout description="PocketNT is a user-mode NT kernel for Android. It runs unmodified Windows on ARM64 programs as ordinary Android processes: no virtual machine, no translation, no JIT.">
      <Head>
        <title>PocketNT: Windows on Arm programs, natively on Android</title>
      </Head>
      <div className={styles.wrap}>
        <header>
          <h1 className={styles.title}>Windows on Arm programs, natively on Android</h1>
          <p className={styles.lead}>
            PocketNT is an NT kernel that runs as an ordinary Android app. Unmodified ARM64 programs run on the phone's own
            processor, with no virtual machine, no translation and no JIT.
          </p>
          <div className={styles.go}>
            <Link className={styles.main} to={`${github}/releases/latest`}>Download the APK</Link>
            <Link to="/docs/install">How to install it</Link>
            <Link to="/blog/how-pocketnt-works">How it works</Link>
          </div>
          <div className={styles.phone}>
            <img src="/images/start.jpg" width={1600} height={717} alt="A Windows desktop on a phone, with the Start menu open: File Explorer, Notepad, Command Prompt, Task Manager, Registry Editor and a list of programs" />
          </div>
        </header>
        <main>
          <section id="video">
            <h2>From the download to the desktop</h2>
            <Video />
          </section>

          <section id="how" className={styles.two}>
            <div>
              <h2>The DLLs are Microsoft's. The kernel is not.</h2>
              <p>
                A phone and a Windows on Arm laptop have the same kind of processor. What a Windows program lacks on Android is
                the kernel it calls: for memory, files, windows, and everything else.
              </p>
              <p>
                PocketNT is that kernel. It loads the program and Windows' own DLLs into an Android process, catches each system
                call they make, and answers it.
              </p>
              <p>Every Windows process is an Android process. Direct3D 11 draws through the phone's Vulkan driver.</p>
              <p>
                <Link to="/blog/how-pocketnt-works">The ideas behind it</Link>, or <Link to="/docs/architecture">the architecture, part by part</Link>
              </p>
            </div>
            <div className={styles.stack}>
              <div><strong>A Windows program</strong><span>unmodified, ARM64</span></div>
              <div><strong>Windows' own DLLs</strong><span>ntdll, kernel32, user32, d3d11 and the rest</span></div>
              <div className={styles.cross}>svc: system calls, caught with seccomp</div>
              <div className={styles.ours}><strong>PocketNT</strong><span>NT kernel, window manager, GDI, graphics and sound drivers</span></div>
              <div><strong>Android</strong><span>Linux kernel, Vulkan driver</span></div>
            </div>
          </section>

          <section>
            <h2>Programs you know</h2>
            <p>These run with version 0.1.7.</p>
            <div className={styles.two}>
              <Picture name="firefox" alt="Firefox showing the website of PocketNT">Firefox. Microsoft Edge runs too.</Picture>
              <Picture name="vscode" alt="Visual Studio Code with a small web server in JavaScript">Visual Studio Code, an Electron program.</Picture>
              <Picture name="libreoffice" alt="LibreOffice Writer with a short letter">LibreOffice Writer, installed from its MSI package.</Picture>
              <Picture name="paintnet" alt="Paint.NET with a picture, its tools, history, layers and colors">Paint.NET, on a current .NET.</Picture>
            </div>
            <p>
              Git, Node.js, Python, PowerShell 7, 7-Zip, Notepad++, VLC and others are tested with every version.{' '}
              <Link to="/docs/programs">The list of programs that work</Link>
            </p>
          </section>

          <section>
            <h2>A desktop, and more than one program on it</h2>
            <div className={styles.two}>
              <Picture name="explorer" alt="File Explorer with its ribbon and the folders Desktop, Documents, Downloads, Pictures, Music and Videos">File Explorer: copy, move, rename, undo, the Recycle Bin.</Picture>
              <Picture name="switcher" alt="The window switcher with thumbnails of PowerShell, Task Manager and File Explorer">PocketNT's own taskbar and window switcher.</Picture>
            </div>
            <p>
              On the phone, one finger scrolls and two zoom, the keyboard comes when you tap a text field, and any program can have
              an Android window of its own, with an icon on the Home screen.
            </p>
          </section>

          <section id="install" className={styles.two}>
            <div>
              <h2>Install it with nothing but the phone</h2>
              <p>You need an arm64 phone or tablet with Android 12 or later, about 13 GB of free space, and a license for Windows 11.</p>
              <ol>
                <li><Link to={`${github}/releases/latest`}>Download the APK</Link> and open it. Android asks first whether your browser may install apps.</li>
                <li>Choose English or Simplified Chinese for Windows, and accept Microsoft's terms.</li>
                <li>Tap <em>Download and install</em>. The app gets Windows 11 for Arm from Microsoft's server, checks it and installs it.</li>
              </ol>
              <p>The app itself contains no Windows files. <Link to="/docs/windows-image">Where they come from</Link></p>
            </div>
            <Picture name="setup" alt="The setup page with two choices: download Windows from Microsoft, or choose an ESD file">Or bring the file from a computer.</Picture>
          </section>

          <section id="limits">
            <h2>What to know before you try</h2>
            <dl className={styles.limits}>
              <div><dt>Young</dt><dd>The first public version came out on 25 December 2026. Many programs will not start yet.</dd></div>
              <div><dt>One phone</dt><dd>It is developed and tested on a Pixel 10 Pro. On other phones it depends on what their owners report. <Link to={`${github}/issues`}>Tell us how yours does.</Link></dd></div>
              <div><dt>ARM64 only</dt><dd>Programs for Intel and AMD processors do not run, by design. Many programs have an ARM64 version.</dd></div>
              <div><dt>No Store apps</dt><dd>Settings, the Store and other packaged apps do not run.</dd></div>
              <div><dt>Security</dt><dd>Windows programs have the rights of the app and no more, but the walls Windows puts between programs are not enforced. Open only what you trust.</dd></div>
            </dl>
            <p><Link to="/docs/roadmap">The roadmap and all known limits</Link></p>
          </section>
        </main>
      </div>
    </Layout>
  );
}
