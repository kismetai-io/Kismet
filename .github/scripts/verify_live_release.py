import argparse
from html.parser import HTMLParser
import json
from pathlib import Path
import re
import time
from urllib.parse import urlencode
from urllib.error import HTTPError
from urllib.request import HTTPRedirectHandler, Request, build_opener, urlopen

from release_gate import ENGINES, PLATFORMS, archive_key, validate_version


INSTALLER_PATH = '/api/v1/releases/latest'
VERIFIER_CLIENT = 'release-verifier'
# The download page may link through this first-party route, which redirects
# to the archive. Such links are checked by resolving the redirect.
DOWNLOAD_ROUTE = '/api/v1/download?'
# Contains 'bot' so the site's analytics do not count these requests.
USER_AGENT = 'Kismet release verification bot'
POLL_INTERVAL = 15


def expected_archives(receipt, releases_base_url):
    version = validate_version(receipt['version'])
    assets = {asset['name']: asset for asset in receipt['assets']}
    archives = {}
    for engine in ENGINES:
        for platform in PLATFORMS:
            name = f'KismetAI-{version}-UE{engine}-{platform}-release.zip'
            asset = assets.get(name)
            if (not asset or type(asset.get('size')) is not int or asset['size'] <= 0
                    or not re.fullmatch(r'[0-9a-f]{64}', asset.get('sha256') or '')):
                raise ValueError(f'Invalid release receipt entry for {name}')
            archives[engine, platform] = {
                'url': releases_base_url.rstrip('/') + '/' + archive_key(version, asset),
                'size': asset['size'],
                'sha256': asset['sha256'],
            }
    return version, archives


class DownloadPage(HTMLParser):
    def __init__(self):
        super().__init__()
        self.versions = []
        self.archives = {}
        self._div_depth = 0
        self._latest_depth = None
        self._button_text = None
        self._archive_url = None
        self._archive_depth = None
        self._paragraph_text = None

    def handle_starttag(self, tag, attrs):
        attributes = dict(attrs)
        if tag == 'div':
            self._div_depth += 1
        elif tag == 'button' and attributes.get('aria-expanded') == 'true':
            self._button_text = []
        elif tag == 'a' and self._latest_depth is not None:
            href = attributes.get('href') or ''
            if href.endswith('.zip') or href.startswith(DOWNLOAD_ROUTE):
                self._archive_url = href
                self._archive_depth = self._div_depth
                self.archives[href] = None
        elif tag == 'p' and self._archive_depth == self._div_depth:
            self._paragraph_text = []

    def handle_data(self, data):
        if self._button_text is not None:
            self._button_text.append(data)
        if self._paragraph_text is not None:
            self._paragraph_text.append(data)

    def handle_endtag(self, tag):
        if tag == 'button' and self._button_text is not None:
            title = ''.join(self._button_text).strip()
            match = re.fullmatch(r'v([0-9]+\.[0-9]+\.[0-9]+)\s*Latest', title)
            if match:
                self.versions.append(match[1])
                self._latest_depth = self._div_depth
            self._button_text = None
        elif tag == 'p' and self._paragraph_text is not None:
            match = re.fullmatch(r'SHA-256:\s*([0-9a-f]{64})', ''.join(self._paragraph_text).strip())
            if match:
                self.archives[self._archive_url] = match[1]
            self._paragraph_text = None
        elif tag == 'div':
            if self._archive_depth == self._div_depth:
                self._archive_url = self._archive_depth = None
            if self._latest_depth == self._div_depth:
                self._latest_depth = None
            self._div_depth -= 1


def verify_fields(surface, variant, expected, actual):
    label = ' '.join(variant)
    for field, value in expected.items():
        if actual.get(field) != value:
            raise ValueError(f'{surface} {label} {field}: expected {value!r}, got {actual.get(field)!r}')


def verify_json_manifest(body, version, archives):
    surface = 'JSON installer manifest'
    try:
        manifest = json.loads(body)
    except json.JSONDecodeError as error:
        raise ValueError(f'{surface} is not valid JSON') from error
    latest = manifest.get('latest') if isinstance(manifest, dict) else None
    actual_version = latest.get('version') if isinstance(latest, dict) else None
    if actual_version != version:
        raise ValueError(f'{surface}: expected latest release {version}, got {actual_version!r}')

    assets = latest.get('assets')
    if not isinstance(assets, list):
        raise ValueError(f'{surface} has no asset list')
    published = {}
    for asset in assets:
        if not isinstance(asset, dict) or not all(isinstance(asset.get(key), str) for key in ('engine', 'platform')):
            raise ValueError(f'{surface} has an invalid asset variant')
        variant = asset['engine'], asset['platform']
        if variant in published:
            raise ValueError(f'{surface} has duplicate variant {" ".join(variant)}')
        published[variant] = asset
    for variant, expected in archives.items():
        if variant not in published:
            raise ValueError(f'{surface} is missing {" ".join(variant)}')
        verify_fields(surface, variant, expected, published[variant])
    unexpected = published.keys() - archives.keys()
    if unexpected:
        raise ValueError(f'{surface} has unexpected variants {sorted(unexpected)}')


def verify_download_page(body, version, archives, resolve=None):
    page = DownloadPage()
    page.feed(body)
    page.close()
    if page.versions != [version]:
        actual = ', '.join(f'v{value}' for value in page.versions) or 'no visible latest release'
        raise ValueError(f'Download page: expected latest release v{version}, got {actual}')

    links = {}
    for href, sha256 in page.archives.items():
        if href.startswith(DOWNLOAD_ROUTE):
            if resolve is None:
                raise ValueError(f'Download page link {href} needs redirect resolution')
            url = resolve(href)
            if not url:
                raise ValueError(f'Download page link {href} does not redirect to an archive')
        else:
            url = href
        if url in links:
            raise ValueError(f'Download page links to {url} more than once')
        links[url] = sha256

    for variant, archive in archives.items():
        url = archive['url']
        if url not in links:
            raise ValueError(f'Download page {" ".join(variant)} is missing archive URL {url}')
        verify_fields('Download page', variant, {'sha256': archive['sha256']}, {'sha256': links[url]})
    unexpected = links.keys() - {archive['url'] for archive in archives.values()}
    if unexpected:
        raise ValueError(f'Download page has unexpected archive URLs {sorted(unexpected)}')


def verify_release(version, archives, fetch, resolve=None):
    verify_json_manifest(fetch(INSTALLER_PATH), version, archives)
    verify_download_page(fetch('/download'), version, archives, resolve)
    for (engine, platform), archive in archives.items():
        # client=release-verifier gets the same answer but is never counted as
        # installer activity in the site's acquisition analytics.
        query = urlencode({'format': 'text', 'channel': 'stable', 'engine': engine, 'platform': platform,
                           'client': VERIFIER_CLIENT})
        lines = fetch(f'{INSTALLER_PATH}?{query}').splitlines()
        if len(lines) != 4:
            raise ValueError(f'Text installer manifest {engine} {platform}: expected four lines, got {len(lines)}')
        actual = dict(zip(('version', 'url', 'size', 'sha256'), lines))
        expected = {'version': version, **archive, 'size': str(archive['size'])}
        verify_fields('Text installer manifest', (engine, platform), expected, actual)


def wait_for_release(check, timeout=300):
    deadline = time.monotonic() + timeout
    last_error = None
    while last_error is None or time.monotonic() < deadline:
        try:
            check()
            return
        except (ValueError, OSError) as error:
            last_error = error
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                break
            print(f'Waiting for public release: {error}', flush=True)
            time.sleep(min(POLL_INTERVAL, remaining))
    raise RuntimeError(f'Public release did not match within {timeout}s: {last_error}') from last_error


def main():
    parser = argparse.ArgumentParser(description='Verify a published Kismet release on the public site')
    parser.add_argument('--receipt', type=Path, default=Path('release-assets/release-receipt.json'))
    parser.add_argument('--releases-base-url', required=True)
    parser.add_argument('--site-url', default='https://kismetai.io')
    args = parser.parse_args()

    def request(path):
        return Request(args.site_url.rstrip('/') + path, headers={'User-Agent': USER_AGENT})

    def fetch(path):
        try:
            with urlopen(request(path), timeout=10) as response:
                return response.read().decode('utf-8')
        except OSError as error:
            raise OSError(f'{path}: {error}') from error

    class NoRedirect(HTTPRedirectHandler):
        def redirect_request(self, *args, **kwargs):
            return None

    no_redirect = build_opener(NoRedirect)

    def resolve(path):
        try:
            no_redirect.open(request(path), timeout=10).close()
            return None
        except HTTPError as error:
            if error.code in (301, 302, 303, 307, 308):
                return error.headers.get('Location')
            raise OSError(f'{path}: {error}') from error
        except OSError as error:
            raise OSError(f'{path}: {error}') from error

    try:
        version, archives = expected_archives(json.loads(args.receipt.read_text()), args.releases_base_url)
        wait_for_release(lambda: verify_release(version, archives, fetch, resolve))
    except (ValueError, OSError, RuntimeError) as error:
        parser.exit(1, f'{error}\n')
    print(f'Verified public release v{version}: download page and installer manifests match all {len(archives)} builds')


if __name__ == '__main__':
    main()
