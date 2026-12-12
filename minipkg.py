#!/usr/bin/env python3
"""minipkg: A small package manager: libsolv resolves dependencies, rpm installs."""
import argparse
import concurrent.futures
import configparser
import hashlib
import os
import platform
import re
import subprocess
import sys
import threading
import types
import urllib.parse
import urllib.request
import xml.etree.ElementTree as ET
from pathlib import Path

try:
    import solv
except ImportError:
    sys.exit("python3-solv is required (dnf/apt install python3-solv)")

NS = {"r": "http://linux.duke.edu/metadata/repo"}


__version__ = "1.0.0"

LOGO = r"""
        *************       *************
     ******************* *******************
    ******************************************
  *********************************************
 ************   *****************   ************
 *********         ***********         **********
*********           *********           *********
"""


class Surum(argparse.Action):
    """--version: prints the logo as is (argparse would rewrap it)."""

    def __init__(self, option_strings, dest, **kw):
        super().__init__(option_strings, dest, nargs=0, **kw)

    def __call__(self, parser, *_):
        print(LOGO.strip("\n"))
        print(f"\n{parser.prog} {__version__}")
        parser.exit()


def gomulu_ortam():
    """In the bundled binary, use the rpm tools and files packed inside it."""
    paket = getattr(sys, "_MEIPASS", None)
    if not paket:
        return
    os.environ["PATH"] = f"{paket}/bin:" + os.environ.get("PATH", "/usr/bin:/bin")
    os.environ["RPM_CONFIGDIR"] = f"{paket}/rpm"
    if os.path.exists(f"{paket}/certs/ca.crt"):
        os.environ.setdefault("SSL_CERT_FILE", f"{paket}/certs/ca.crt")


class Hata(Exception):
    pass


class Ilerleme:
    """'name   %50 [/]' line. A thread keeps it spinning while waiting for data."""

    def __init__(self, ad):
        self.ad, self.alinan, self.toplam = ad, 0, 0
        self.parcalar = []  # one counter per parallel download
        self.dur = threading.Event()
        self.is_parcacigi = threading.Thread(target=self.dondur, daemon=True)

    def yaz(self, isaret):
        alinan = self.alinan + sum(x.alinan for x in self.parcalar)
        yuzde = min(99, alinan * 100 // self.toplam) if self.toplam else 0
        if isaret == "✓":
            yuzde = 100
        print(f"\r{self.ad:<30} %{yuzde:<3} [{isaret}]", end="", flush=True)

    def dondur(self):
        i = 0
        while not self.dur.wait(0.1):
            self.yaz("|/-\\"[i % 4])
            i += 1

    def __enter__(self):
        if sys.stdout.isatty():
            self.is_parcacigi.start()
        return self

    def __exit__(self, tip, *_):
        self.dur.set()
        if self.is_parcacigi.is_alive():
            self.is_parcacigi.join()
        self.yaz("✗" if tip else "✓")
        print()


def indir(url, hedef, ilerleme=None):
    tmp = hedef.with_name(hedef.name + ".part")
    try:
        with urllib.request.urlopen(url, timeout=60) as src, open(tmp, "wb") as dst:
            while parca := src.read(64 * 1024):
                dst.write(parca)
                if ilerleme:
                    ilerleme.alinan += len(parca)
    except OSError as e:
        tmp.unlink(missing_ok=True)
        raise Hata(f"download failed: {url}: {e}")
    tmp.replace(hedef)


def dogrula(yol, algo, beklenen):
    algo = "sha1" if algo == "sha" else algo
    with open(yol, "rb") as f:
        h = hashlib.file_digest(f, algo).hexdigest()
    if h != beklenen:
        yol.unlink()
        raise Hata(f"checksum mismatch: {yol.name}")


def surum(root):
    """$releasever: VERSION_ID from os-release."""
    for yol in (Path(root, "etc/os-release"), Path("/etc/os-release")):
        if yol.exists():
            for satir in yol.read_text().splitlines():
                if satir.startswith("VERSION_ID="):
                    return satir.split("=", 1)[1].strip("\"'")
    raise Hata("cannot determine $releasever")


def metalink_oku(yol):
    """Returns (mirror URLs, accepted sha256 sums for repomd.xml)."""
    agac = ET.parse(yol)
    yansilar = [e.text.strip().removesuffix("repodata/repomd.xml")
                for e in agac.iter() if e.tag.endswith("}url")
                and e.get("protocol") in ("https", "http", "file")]
    yansilar.sort(key=lambda u: not u.startswith("https"))  # https first
    toplamlar = {e.text.strip() for e in agac.iter()
                 if e.tag.endswith("}hash") and e.get("type") == "sha256"}
    return yansilar, toplamlar


class Depo:
    def __init__(self, ad, bolum, cache, releasever):
        self.ad = ad

        def ac(deger):
            deger = deger.replace("$basearch", platform.machine())
            deger = deger.replace("$releasever", releasever)
            if "$" in deger:
                raise Hata(f"{ad}: unknown variable: {deger}")
            return deger

        self.baseurl = ac(bolum["baseurl"].split()[0]) if "baseurl" in bolum else None
        self.metalink = ac(bolum["metalink"]) if "metalink" in bolum else None
        self.gpg = bolum.getboolean("gpgcheck", fallback=True)
        self.anahtarlar = [ac(k) for k in bolum.get("gpgkey", "").replace(",", " ").split()]
        self.dizin = cache / releasever / ad

    def yansilar(self):
        dosya = self.dizin / "mirrors"
        if not dosya.exists():
            raise Hata(f"{self.ad}: no cache, run 'update' first")
        return dosya.read_text().split()

    def guncelle(self):
        with Ilerleme(self.ad) as ilerleme:
            self.yansi_dene(ilerleme)

    def yansi_dene(self, ilerleme):
        self.dizin.mkdir(parents=True, exist_ok=True)
        if self.baseurl:
            adaylar, toplamlar = [self.baseurl], set()
        else:
            ml = self.dizin / "metalink.xml"
            indir(self.metalink, ml)
            adaylar, toplamlar = metalink_oku(ml)
        hata = Hata(f"{self.ad}: no usable mirror")
        for i, url in enumerate(adaylar[:5]):
            url = url.rstrip("/") + "/"
            try:
                self.metaveri_indir(url, toplamlar, ilerleme)
            except (Hata, ET.ParseError) as e:  # broken/stale mirror: try the next
                hata = e
                continue
            (self.dizin / "mirrors").write_text("\n".join([url] + adaylar[i + 1:i + 5]))
            return
        raise hata

    def metaveri_indir(self, url, toplamlar, ilerleme):
        repomd = self.dizin / "repomd.xml"
        indir(url + "repodata/repomd.xml", repomd)
        if toplamlar and hashlib.sha256(repomd.read_bytes()).hexdigest() not in toplamlar:
            raise Hata(f"{self.ad}: repomd.xml does not match the metalink")
        kok = ET.parse(repomd)
        veriler = {t: kok.find(f"r:data[@type='{t}']", NS)
                   for t in ("primary", "filelists")}
        for tur, d in veriler.items():
            if d is None:
                raise Hata(f"{self.ad}: {tur} metadata missing")
        ilerleme.alinan = 0  # restart the count if the mirror changes
        ilerleme.toplam = sum(int(d.findtext("r:size", "0", NS))
                              for d in veriler.values())
        for tur, d in veriler.items():
            href = d.find("r:location", NS).get("href")
            toplam = d.find("r:checksum", NS)
            # keep the suffix: solv.xfopen detects compression from the name
            hedef = self.dizin / (tur + "".join(Path(href).suffixes[-2:]))
            for eski in self.dizin.glob(tur + ".*"):
                eski.unlink()
            indir(url + href, hedef, ilerleme)
            dogrula(hedef, toplam.get("type"), toplam.text)

    def yukle(self, pool):
        repo = pool.add_repo(self.ad)
        repo.appdata = self
        for tur, bayrak in (("primary", 0),
                            ("filelists", solv.Repo.REPO_EXTEND_SOLVABLES)):
            dosya = next(self.dizin.glob(tur + ".*"), None)
            if dosya is None:
                raise Hata(f"{self.ad}: no cache, run 'update' first")
            f = solv.xfopen(str(dosya))
            if not f or not repo.add_rpmmd(f, None, bayrak):
                raise Hata(f"{dosya} could not be read: {pool.errstr}")
            f.close()


class Yonetici:
    def __init__(self, a):
        self.a = a
        self.root = os.path.abspath(a.root)
        self.cache = Path(a.cache)

    def depolar(self):
        cp = configparser.ConfigParser(interpolation=None)
        cp.read(sorted(Path(self.a.repodir).glob("*.repo")))
        rv = self.a.releasever or surum(self.root)
        liste = [Depo(ad, cp[ad], self.cache, rv) for ad in cp.sections()
                 if cp[ad].getboolean("enabled", fallback=True)
                 and ("baseurl" in cp[ad] or "metalink" in cp[ad])]
        if not liste:
            raise Hata(f"{self.a.repodir} has no enabled repositories")
        return liste

    def pool(self, uzak=True, yerel=()):
        pool = solv.Pool()
        pool.setdisttype(solv.Pool.DISTTYPE_RPM)  # Debian builds default to deb
        pool.setarch(platform.machine())
        pool.set_rootdir(self.root)
        pool.installed = pool.add_repo("@System")
        if self.root != "/" or os.geteuid() == 0:  # create the database if missing
            self.calistir(["rpmdb", "--root", self.root, "--initdb"])
        if not pool.installed.add_rpmdb(solv.Repo.REPO_USE_ROOTDIR):
            raise Hata(f"cannot read the rpm database: {pool.errstr}")
        if uzak:
            try:
                for d in self.depolar():
                    d.yukle(pool)
            except Hata as e:
                if not yerel:
                    raise
                # a local file may not need any repository at all
                print(f"warning: repositories not fully loaded: {e}", file=sys.stderr)
        self.yerel_paketler = []
        if yerel:
            repo = pool.add_repo("@commandline")
            repo.appdata = {}  # solvable id -> file path
            for yol in yerel:
                if not os.path.isfile(yol):
                    raise Hata(f"file not found: {yol}")
                paket = repo.add_rpm(os.path.abspath(yol), 0)
                if not paket:
                    raise Hata(f"cannot read package: {yol}: {pool.errstr}")
                repo.appdata[paket.id] = os.path.abspath(yol)
                self.yerel_paketler.append(paket.id)
        pool.addfileprovides()
        pool.createwhatprovides()
        return pool

    def sec(self, pool, ad, yalniz_kurulu=False):
        bayrak = (solv.Selection.SELECTION_NAME | solv.Selection.SELECTION_PROVIDES
                  | solv.Selection.SELECTION_CANON | solv.Selection.SELECTION_GLOB
                  | solv.Selection.SELECTION_DOTARCH)
        if ad.startswith("/"):
            bayrak |= solv.Selection.SELECTION_FILELIST
        if yalniz_kurulu:
            bayrak |= solv.Selection.SELECTION_INSTALLED_ONLY
        secim = pool.select(ad, bayrak)
        if secim.isempty():
            raise Hata(f"no matching package: {ad}")
        return secim

    def coz(self, pool, isler, silme_izni=False):
        cozucu = pool.Solver()
        if silme_izni:
            cozucu.set_flag(solv.Solver.SOLVER_FLAG_ALLOW_UNINSTALL, 1)
        sorunlar = cozucu.solve(isler)
        if sorunlar:
            raise Hata("dependency problem:\n" + "\n".join(f"  - {s}" for s in sorunlar))
        tr = cozucu.transaction()
        tr.order()
        return tr

    def uygula(self, tr):
        if tr.isempty():
            print("Nothing to do.")
            return
        kur, sil = [], []
        for p in tr.steps():
            if p.repo.name != "@System":
                kur.append(p)
                print(f"  install/upgrade  {p}  [{p.repo.name}]")
            elif tr.othersolvable(p) is None:
                sil.append(p)
                print(f"  remove           {p}")
        if not self.a.yes and input("Proceed? [y/N] ").strip().lower() != "y":
            raise Hata("cancelled")

        dosyalar = self.paketleri_indir(kur)
        rpm = ["rpm", "--root", self.root]
        # Upgrades are handled by -U; rpm -e only runs for packages
        # that are purely being removed.
        if dosyalar:
            etiket = "upgrading" if len(tr.steps()) > len(kur) else "installing"
            self.rpm_islem(rpm + ["-U"] + dosyalar, etiket, len(tr.steps()))
        if sil:
            kalan = [f"{p.name}-{p.evr.removeprefix('0:')}.{p.arch}" for p in sil]
            # skip packages already obsoleted by -U
            kalan = [n for n in kalan if subprocess.run(
                rpm + ["-q", n], capture_output=True).returncode == 0]
            if kalan:
                self.rpm_islem(rpm + ["-e"] + kalan, "removing", len(kalan))
        print("Done.")

    @staticmethod
    def rpm_islem(komut, etiket, adet):
        """Runs rpm -vv; each finished package advances the bar."""
        mesajlar = []
        with Ilerleme(etiket) as ilerleme:
            ilerleme.toplam = adet
            with subprocess.Popen(komut + ["-vv"], stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, text=True,
                                  errors="replace") as surec:
                for satir in surec.stdout:
                    if re.search(r"\b(install|erase): .+ has \d+ files", satir):
                        ilerleme.alinan += 1
                    elif not satir.startswith("D:"):
                        mesajlar.append(satir)  # warnings, errors, scriptlet output
            if surec.returncode:
                print("\n" + "".join(mesajlar), end="")
                raise Hata("rpm failed")
        # on success show only warnings; the rest of -vv output is noise
        print("".join(m for m in mesajlar if re.match(r"(warning|error)\b", m)), end="")

    def paketleri_indir(self, paketler):
        """Downloads up to 8 packages at once, then verifies them one by one."""
        isler, yerel = [], []
        for p in paketler:  # libsolv is only touched from the main thread
            if p.repo.name == "@commandline":
                yerel.append(self.yerel_denetle(p.repo.appdata[p.id]))
                continue
            depo = p.repo.appdata
            yer, _ = p.lookup_location()
            toplam = p.lookup_checksum(solv.SOLVABLE_CHECKSUM)
            if not yer or not toplam:
                raise Hata(f"{p}: location or checksum missing")
            hedef = depo.dizin / "packages" / Path(yer).name
            hedef.parent.mkdir(exist_ok=True)
            isler.append((depo, yer, hedef, toplam.typestr(), toplam.hex(),
                          p.lookup_num(solv.SOLVABLE_DOWNLOADSIZE)))

        eksik = [i for i in isler if not i[2].exists()]
        if eksik:
            with Ilerleme(f"downloading ({len(eksik)} packages)") as ilerleme:
                ilerleme.toplam = sum(i[5] for i in eksik)
                with concurrent.futures.ThreadPoolExecutor(max_workers=8) as havuz:
                    gorevler = []
                    for depo, yer, hedef, *_ in eksik:
                        sayac = types.SimpleNamespace(alinan=0)
                        ilerleme.parcalar.append(sayac)
                        gorevler.append(havuz.submit(
                            self.yansidan_indir, depo.yansilar(), yer, hedef, sayac))
                    for g in concurrent.futures.as_completed(gorevler):
                        g.result()  # re-raise download errors

        return yerel + [self.paket_denetle(depo, hedef, algo, ozet)
                for depo, _, hedef, algo, ozet, _ in isler]

    @staticmethod
    def yansidan_indir(yansilar, yer, hedef, sayac):
        for i, url in enumerate(yansilar):
            sayac.alinan = 0
            try:
                indir(urllib.parse.urljoin(url, yer), hedef, sayac)
                return
            except Hata:
                if i == len(yansilar) - 1:
                    raise

    def yerel_denetle(self, yol):
        if not self.a.nogpgcheck:
            try:
                self.imza_denetle(yol)
            except Hata as e:
                raise Hata(f"{e} (use --nogpgcheck if you trust the file)")
        return yol

    def imza_denetle(self, yol):
        s = subprocess.run(["rpmkeys", "--root", self.root, "--checksig", str(yol)],
                           capture_output=True, text=True, env={**os.environ, "LC_ALL": "C"})
        if s.returncode or "signatures OK" not in s.stdout:
            raise Hata(f"GPG signature verification failed: {Path(yol).name}")

    def paket_denetle(self, depo, hedef, algo, ozet):
        dogrula(hedef, algo, ozet)
        if depo.gpg:
            for k in depo.anahtarlar:  # only local distribution keys
                if k.startswith("file://") and Path(k[7:]).exists():
                    self.calistir(["rpmkeys", "--root", self.root, "--import", k[7:]])
            self.imza_denetle(hedef)
        return str(hedef.resolve())

    @staticmethod
    def calistir(komut):
        if subprocess.run(komut).returncode:
            raise Hata("rpm failed")

    # --- commands ---
    def update(self):
        for d in self.depolar():
            d.guncelle()

    def install(self):
        yerel = [ad for ad in self.a.package if ad.endswith(".rpm")]
        pool = self.pool(yerel=yerel)
        isler = [pool.Job(solv.Job.SOLVER_INSTALL | solv.Job.SOLVER_SOLVABLE, i)
                 for i in self.yerel_paketler]
        for ad in self.a.package:
            if ad not in yerel:
                isler += self.sec(pool, ad).jobs(solv.Job.SOLVER_INSTALL)
        self.uygula(self.coz(pool, isler))

    def remove(self):
        pool = self.pool(uzak=False)
        isler = []
        for ad in self.a.package:
            isler += self.sec(pool, ad, True).jobs(
                solv.Job.SOLVER_ERASE | solv.Job.SOLVER_CLEANDEPS)
        # dependent packages are listed for confirmation too
        self.uygula(self.coz(pool, isler, silme_izni=True))

    def upgrade(self):
        pool = self.pool()
        is_ = pool.Job(solv.Job.SOLVER_UPDATE | solv.Job.SOLVER_SOLVABLE_ALL, 0)
        self.uygula(self.coz(pool, [is_]))

    def search(self):
        pool = self.pool()
        for kelime in self.a.package:
            bulunan = pool.Dataiterator(
                solv.SOLVABLE_NAME, kelime,
                solv.Dataiterator.SEARCH_SUBSTRING | solv.Dataiterator.SEARCH_NOCASE)
            for p in sorted({d.solvable for d in bulunan}, key=str):
                print(f"{p}  [{p.repo.name}]  {p.lookup_str(solv.SOLVABLE_SUMMARY) or ''}")

    def list(self):
        pool = self.pool(uzak=False)  # solvables are valid only while the pool lives
        for p in sorted(pool.installed.solvables, key=str):
            if p.name != "gpg-pubkey":
                print(p)


def main():
    gomulu_ortam()
    ap = argparse.ArgumentParser(prog="minipkg", description=__doc__)
    ap.add_argument("--version", action=Surum, help="show version and exit")
    ap.add_argument("--root", default="/", help="install root")
    ap.add_argument("--repodir", default="/etc/yum.repos.d")
    ap.add_argument("--cache", default="/var/cache/minipkg")
    ap.add_argument("--releasever", help="override $releasever")
    ap.add_argument("--nogpgcheck", action="store_true",
                    help="skip the signature check for local .rpm files")
    ap.add_argument("-y", "--yes", action="store_true", help="do not ask for confirmation")
    alt = ap.add_subparsers(dest="command", required=True)
    for k in ("update", "upgrade", "list"):
        alt.add_parser(k)
    for k in ("install", "remove", "search"):
        alt.add_parser(k).add_argument("package", nargs="+")
    a = ap.parse_args()
    if a.command in ("update", "install", "remove", "upgrade") and a.root == "/" \
            and os.geteuid() != 0:
        sys.exit(f"error: '{a.command}' requires root, run it with sudo")
    try:
        getattr(Yonetici(a), a.command)()
    except (Hata, ET.ParseError, OSError) as e:
        sys.exit(f"error: {e}")
    except (KeyboardInterrupt, EOFError):
        sys.exit("\ncancelled")


if __name__ == "__main__":
    main()
