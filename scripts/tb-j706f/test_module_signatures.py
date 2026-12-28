# SPDX-License-Identifier: GPL-2.0-only
"""Offline fixtures for installed module signature verification."""
import base64
import contextlib
import hashlib
import io
import json
import struct
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

if __package__:
    from . import module_signatures
else:
    import module_signatures


RELEASE = "4.14.357.revanta.2026.12.4"
CERT1_DER = base64.b64decode(
    "MIIC9DCCAdygAwIBAgIUKQwi9p7pv3NZ4F2Bm+agevqn7FgwDQYJKoZIhvcNAQENBQAwFDESMBAG"
    "A1UEAwwJZml4dHVyZSBBMCAXDTI2MTIyODAyMzQxOVoYDzIxMjYxMjA0MDIzNDE5WjAUMRIwEAYD"
    "VQQDDAlmaXh0dXJlIEEwggEiMA0GCSqGSIb3DQEBAQUAA4IBDwAwggEKAoIBAQCm2PF/VuTP/R7p"
    "W72LV2Gl/OTcvMoyMeiINe+m++8JQiLFSc1DTn0VVEEFH/CZst7LKmMwz6qOoDzKy+VWZOxNI40Z"
    "opB40ftjRMo+PYYCRSexz1qA8Uy8UejrEeeiP0T9reaA/T0kd+CgWsqxxiKT3lz3m8+XVqqiXX+M"
    "4J12cV+AcDBEB6kFn3964b5uXu37IPBWurZRHtn0hCffqZm5Y55qdIGonR1LC+hk+toNcErL6SpE"
    "3K8KJeSEa2R8RiSuqfb7JvRQzGpwCvRPNi5DWLaQNI6ybhorDHg29u7wEWnb0Ikv4FCCrHB1ifsJ"
    "ILdkmCIMHtuqfygHg3MXA7sHAgMBAAGjPDA6MAwGA1UdEwEB/wQCMAAwCwYDVR0PBAQDAgeAMB0G"
    "A1UdDgQWBBQqFxi440oNGzAawu11cR3+EH7MQDANBgkqhkiG9w0BAQ0FAAOCAQEAbq9ksimVwZ5j"
    "EGfkcocZxMAFmhfW7bM6Y0jWq9KoY6Dbb+lLJuVVd8vnf0CA6ZvEiKaJrZ+DxdlPaxCjLm4DMIdp"
    "zgtja6uf/lbGZbp6awhW4SmRjaH3+SOUj3oItKYuYTDNsbOPIA/VyranF1rxOjsM4Ak9jXHBwVI7"
    "R8wvwN7bXBECsDloE2A8X+Is01JGEzf1fTbCcSRsYdmWTCHpw38IDzXrNe4BRefQZ8UxbfXb43n5"
    "IryQpuBBxJvtbVkY3wurXwYnkcNz3BTGCOo/OPazyJWoaLRbn43VSCRtCXNAKelATXsQmbKKIdNl"
    "hskvYf8LPzKpdD38ZpgS3sdP2g=="
)
CERT2_DER = base64.b64decode(
    "MIIC9DCCAdygAwIBAgIUe21pY1ygZETYsQlnrCi2C4tTPNQwDQYJKoZIhvcNAQENBQAwFDESMBAG"
    "A1UEAwwJZml4dHVyZSBCMCAXDTI2MTIyODAyMzQxOVoYDzIxMjYxMjA0MDIzNDE5WjAUMRIwEAYD"
    "VQQDDAlmaXh0dXJlIEIwggEiMA0GCSqGSIb3DQEBAQUAA4IBDwAwggEKAoIBAQC9er/2vbbOw+96"
    "u+H+Hfo321URu75kuoerG/Qt2oCyzMAFVzoaPQVGH5cbOl5y4HBzM1fY2X00dncTL691ZYH44pTd"
    "QB4RO6Ud1zNNVlpzKrUn8rLEyrKnYKmo3Aq36Y6xfzMx6eeFPiMfBuxU6DEyeQJlFeOrOb5Ttd2I"
    "9kU36m2mesNiyaRegxVFNSY4Fv3VATdmuvy1ScptssCqu/YPnbZmoUwHLCcwh/6/CrWO8niuYWqh"
    "Z2XFQG/ea2c5cru834ZMz4DNgk0EDg3IDuNrzYO4FzRmEiYGieuL7FVDk0EtD8iQ7WrURsTW+onR"
    "uLYWKSsQKnWzm3HeTgXXrLOxAgMBAAGjPDA6MAwGA1UdEwEB/wQCMAAwCwYDVR0PBAQDAgeAMB0G"
    "A1UdDgQWBBRF7bKboT9n8v3pu3x786Zb0cK7HTANBgkqhkiG9w0BAQ0FAAOCAQEAN4xRII0W8mql"
    "A6ZCWloBo++WTtQ7crUF1PdTHjRGwevUxpOVwTv3EajpeTiTDbH12Pw8+Sto/HurRAIbQXcY+IBV"
    "Pj0E30cUymjjE8e4AOgSLdBdik9LLG5mF4zbrjxeHkVk2wwUCX+2wf2A0kL0KjYKQcDd16lckAQQ"
    "3cVxgqn+ZiCi4eEk12L+z6RtfjEH07QdVdm3bftZXtOMS4z9iqfAYpOJTZKhYrAgIs2J7yk58Rsq"
    "clT4+g5EOU3VnHgOYHwpnSycjwXBLzutmf0txT3Zuj5AIvf0d5gEDICnNHF0uk4wXaRfvEt/N8es"
    "rxE2nCTCwz82w7h3aATcGc8T7Q=="
)
SIGNED_SHA512 = base64.b64decode(
    "f0VMRgIBAQAAAAAAAAAAAAEAtwABAAAAAAAAAAAAAAAAAAAAAAAAAOAAAAAAAAAAAAAAAEAAAAAA"
    "AEAABAADAEo3MDZGLVRFWFQtTUFSS0VSAHZlcm1hZ2ljPTQuMTQuMzU3LnJldmFudGEuMjAyNi4x"
    "Mi40IFNNUCBwcmVlbXB0IG1vZF91bmxvYWQgbW9kdmVyc2lvbnMgYWFyY2g2NABsaWNlbnNlPUdQ"
    "TABuYW1lPWZpeHR1cmUAAAAAAAAALnRleHQALm1vZGluZm8ALnNoc3RydGFiAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAEAAAAGAAAAAAAAAAAAAAAAAAAAQAAAAAAAAAASAAAAAAAAAAAAAAAAAAAABAAAAAAA"
    "AAAAAAAAAAAAAAYAAAABAAAAAAAAAAAAAAAAAAAAAAAAAFIAAAAAAAAAaAAAAAAAAAAAAAAAAAAA"
    "AAEAAAAAAAAAAAAAAAAAAAAPAAAAAwAAAAAAAAAAAAAAAAAAAAAAAADAAAAAAAAAABkAAAAAAAAA"
    "AAAAAAAAAAABAAAAAAAAAAAAAAAAAAAAMIAGCSqGSIb3DQEHAqCAMIACAQExDTALBglghkgBZQME"
    "AgMwgAYJKoZIhvcNAQcBAAAxggFVMIIBUQIBATAsMBQxEjAQBgNVBAMMCWZpeHR1cmUgQQIUKQwi"
    "9p7pv3NZ4F2Bm+agevqn7FgwCwYJYIZIAWUDBAIDMA0GCSqGSIb3DQEBAQUABIIBAJ4YkNZo5nvl"
    "xq314l34kuTrgMbxdDZ83kQqVU+LaF4XsP39ipgxt9NCm2Gp1U94vDBZbMuSk8hTf6xyWO6m8KCt"
    "soEtGDlhLcXUdP7z89BdD3kIdBdq0kOKTEMCI8Hwhco8Ie+5rPSzVjCEal/R4NdONGQbNnynOT1/"
    "MZBYqsdJhf7djS9D75oupS/svUR7HPkzOjhjJtVxGE47hbIYddhVLWr79NgLE3BwJWz1TpNRrth4"
    "v1VtY1BTIHSwI2DSH9A4vfcnw98MUs9LTleuuaYrqkJZS2br+odWR6vtq1KVLWJvdkkZhP8YUHwG"
    "o1ePmCOp1MzUunuIgJY9btj11tYAAAAAAAAAAAIAAAAAAAAAAZF+TW9kdWxlIHNpZ25hdHVyZSBh"
    "cHBlbmRlZH4K"
)

MODULE_A = "drivers/char/rdbg.ko"
MODULE_B = "net/bridge/br_netfilter.ko"
MARKER = module_signatures.MODULE_SIGNATURE


def signed(content, signature=b"signature"):
    info = struct.pack(">8BI", 0, 0, 2, 0, 0, 0, 0, 0, len(signature))
    return content + signature + info + MARKER


def make_elf(vermagic=None, debug=False, modinfo=True, machine=183):
    sections = [(".text", 1, 6, b"J706F-TEXT-MARKER\x00")]
    if modinfo:
        entries = [f"vermagic={vermagic}".encode()]
        sections.append((".modinfo", 1, 0, b"\0".join(entries) + b"\0"))
    if debug:
        sections.append((".debug_info", 1, 0, b"not stripped\x00"))
    sections.append((".shstrtab", 3, 0, b""))
    names = []
    name_offsets = []
    offset = 0
    for name, *_ in sections:
        raw = name.encode() + b"\0"
        name_offsets.append(offset)
        names.append(raw)
        offset += len(raw)
    shstrtab = b"".join(names)
    sections[-1] = (".shstrtab", 3, 0, shstrtab)
    header_size = 64
    content = bytearray()
    layout = {}
    for name, typ, flags, data in sections:
        alignment = 1 if name != ".text" else 4
        while (header_size + len(content)) % alignment:
            content.append(0)
        start = header_size + len(content)
        content.extend(data)
        layout[name] = (start, len(data), typ, flags)
    while (header_size + len(content)) % 8:
        content.append(0)
    section_offset = header_size + len(content)
    shdrs = [(0, 0, 0, 0, 0, 0, 0, 0, 0, 0)]
    for index, (name, *_rest) in enumerate(sections):
        start, size, typ, flags = layout[name]
        shdrs.append((name_offsets[index], typ, flags, 0, start, size,
                      0, 0, 1, 0))
    for shdr in shdrs:
        content.extend(struct.pack("<IIQQQQIIQQ", *shdr))
    ident = b"\x7fELF\x02\x01\x01" + b"\0" * 9
    header = struct.pack("<16sHHIQQQIHHHHHH", ident, 1, machine, 1, 0, 0,
                         section_offset, 0, 64, 0, 0, 64, len(shdrs),
                         len(sections))
    return header + bytes(content)


def pem_cert(der):
    text = base64.b64encode(der).decode("ascii")
    lines = "\n".join(text[i:i + 64] for i in range(0, len(text), 64))
    return (f"-----BEGIN CERTIFICATE-----\n{lines}\n"
            "-----END CERTIFICATE-----\n").encode("ascii")


class SignatureTest(unittest.TestCase):
    def fixture(self, cert=CERT1_DER, modules=None, image=None):
        temporary = TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        out = Path(temporary.name)
        cert_path = out / "certs/signing_key.x509"
        cert_path.parent.mkdir(parents=True)
        cert_path.write_bytes(cert)
        boot = out / "arch/arm64/boot"
        boot.mkdir(parents=True)
        if image is None:
            image = b"ARM\x64" + b"\0" * 16 + CERT1_DER + b"\0" * 16
        (boot / "Image").write_bytes(image)
        if modules is None:
            modules = {MODULE_A: SIGNED_SHA512, MODULE_B: SIGNED_SHA512}
        root = out / "modinst/lib/modules" / RELEASE / "kernel"
        for name, data in modules.items():
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        return out, list(modules)

    def fails(self, out, modules, pattern):
        stdout, stderr = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            with self.assertRaisesRegex(ValueError, pattern):
                module_signatures.verify_signatures(out, RELEASE, modules)
        self.assertEqual(stdout.getvalue(), "")
        self.assertEqual(stderr.getvalue(), "")

    def test_verify_success_and_return_hashes(self):
        out, modules = self.fixture()
        stdout, stderr = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            result = module_signatures.verify_signatures(out, RELEASE, modules)
        self.assertEqual(stdout.getvalue(), "")
        self.assertEqual(stderr.getvalue(), "")
        digest = hashlib.sha256(CERT1_DER).hexdigest()
        self.assertEqual(result["release"], RELEASE)
        self.assertEqual(result["cert_sha256"], digest)
        self.assertEqual(result["signer_cert_sha256"], digest)
        expected = {
            MODULE_A: hashlib.sha256(SIGNED_SHA512).hexdigest(),
            MODULE_B: hashlib.sha256(SIGNED_SHA512).hexdigest(),
        }
        self.assertEqual(result["modules"], expected)
        self.assertEqual(json.loads(json.dumps(result)), result)
        self.assertFalse(list(out.rglob("*.pem")))

    def test_pem_certificate_uses_der_digest(self):
        out, modules = self.fixture(cert=pem_cert(CERT1_DER))
        result = module_signatures.verify_signatures(out, RELEASE, modules)
        self.assertEqual(result["cert_sha256"],
                         hashlib.sha256(CERT1_DER).hexdigest())

    def test_arm64_elf_stripped_and_vermagic(self):
        out, modules = self.fixture(modules={MODULE_A: b"BAD!" + SIGNED_SHA512[4:]})
        self.fails(out, modules, "ELF module")

        bad_machine = bytearray(SIGNED_SHA512)
        bad_machine[18:20] = struct.pack("<H", 62)
        out, modules = self.fixture(modules={MODULE_A: bytes(bad_machine)})
        self.fails(out, modules, "ARM64")

        unstripped = signed(make_elf(RELEASE + " SMP aarch64", debug=True),
                            b"not-a-cms-signature")
        out, modules = self.fixture(modules={MODULE_A: unstripped})
        self.fails(out, modules, "not stripped")

        missing_info = signed(make_elf(RELEASE + " SMP aarch64", modinfo=False),
                              b"not-a-cms-signature")
        out, modules = self.fixture(modules={MODULE_A: missing_info})
        self.fails(out, modules, r"\.modinfo")

        wrong_release = SIGNED_SHA512.replace(b"2026.12.4", b"2026.12.5")
        out, modules = self.fixture(modules={MODULE_A: wrong_release})
        self.fails(out, modules, "vermagic")

        wrong_arch = SIGNED_SHA512.replace(b"aarch64", b"x86_64!")
        out, modules = self.fixture(modules={MODULE_A: wrong_arch})
        self.fails(out, modules, "vermagic")

    def test_signature_trailer_and_pkcs7_negatives(self):
        out, modules = self.fixture(modules={MODULE_A: SIGNED_SHA512[:-1]})
        self.fails(out, modules, "signature trailer")

        out, modules = self.fixture(modules={MODULE_A: SIGNED_SHA512 + b"x"})
        self.fails(out, modules, "signature trailer")

        bad_id = bytearray(SIGNED_SHA512)
        bad_id[-len(MARKER) - 12 + 2] = 1
        out, modules = self.fixture(modules={MODULE_A: bytes(bad_id)})
        self.fails(out, modules, "signature information")

        bad_length = bytearray(SIGNED_SHA512)
        bad_length[-len(MARKER) - 4:-len(MARKER)] = struct.pack(">I", 0xFFFFFFFF)
        out, modules = self.fixture(modules={MODULE_A: bytes(bad_length)})
        self.fails(out, modules, "signature length")

        sha512_oid = bytes.fromhex("608648016503040203")
        sha256_oid = bytes.fromhex("608648016503040201")
        self.assertIn(sha512_oid, SIGNED_SHA512)
        wrong_hash = SIGNED_SHA512.replace(sha512_oid, sha256_oid)
        out, modules = self.fixture(modules={MODULE_A: wrong_hash})
        self.fails(out, modules, "SHA-512")

        tampered = SIGNED_SHA512.replace(b"J706F-TEXT-MARKER", b"X706F-TEXT-MARKER")
        out, modules = self.fixture(modules={MODULE_A: tampered})
        self.fails(out, modules, "CMS signature verification failed")

        wrong_cert_image = b"ARM\x64" + CERT2_DER
        out, modules = self.fixture(cert=CERT1_DER, image=wrong_cert_image)
        self.fails(out, modules, "pinned to")

        out, modules = self.fixture(cert=CERT2_DER,
                                     image=b"ARM\x64" + CERT2_DER)
        self.fails(out, modules, "CMS signature verification failed")

        out, modules = self.fixture(cert=b"not a certificate",
                                     image=b"ARM\x64not a certificate")
        self.fails(out, modules, "signing certificate")

        key_marker = CERT1_DER + b"-----BEGIN PRIVATE KEY-----"
        out, modules = self.fixture(cert=key_marker,
                                     image=b"ARM\x64" + CERT1_DER)
        self.fails(out, modules, "private key")

    def test_module_set_paths_and_symlinks(self):
        out, modules = self.fixture()
        self.fails(out, [MODULE_A], "unexpected modules")
        self.fails(out, modules + ["missing.ko"], "Missing modules")
        self.fails(out, [], "No modules")
        self.fails(out, [MODULE_A, MODULE_A], "Duplicate")

        product = {MODULE_A: SIGNED_SHA512,
                   "unexpected/extra-module.ko": SIGNED_SHA512}
        out, modules = self.fixture(modules=product)
        self.fails(out, [MODULE_A], "unexpected modules")

        out, _ = self.fixture()
        for bad in ("../escape.ko", "/absolute.ko", "dir//double.ko",
                    "dir/./dot.ko", "module.txt", "dir\\win.ko"):
            with self.subTest(bad=bad):
                self.fails(out, [bad], "Invalid module path")

        outside = out / "outside.ko"
        outside.write_bytes(SIGNED_SHA512)
        root = out / "modinst/lib/modules" / RELEASE / "kernel"
        link = root / "drivers/link.ko"
        link.parent.mkdir(parents=True, exist_ok=True)
        link.symlink_to(outside)
        self.fails(out, [MODULE_A, MODULE_B, "drivers/link.ko"],
                   "Invalid module file|Missing modules")

        with self.assertRaises(ValueError):
            module_signatures.verify_signatures(out, "../release", [MODULE_A])
        with self.assertRaises(ValueError):
            module_signatures.verify_signatures(out / "absent", RELEASE, [MODULE_A])

    def test_missing_certificate_and_image(self):
        out, modules = self.fixture()
        (out / "certs/signing_key.x509").unlink()
        self.fails(out, modules, "signing certificate")

        out, modules = self.fixture()
        (out / "arch/arm64/boot/Image").unlink()
        self.fails(out, modules, "Image")


if __name__ == "__main__":
    unittest.main()
