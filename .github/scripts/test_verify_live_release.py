import json
import unittest
from unittest.mock import Mock, patch

import verify_live_release as check


VERSION = '0.10.2'
API = '/api/v1/releases/latest'
ARCHIVES = {
    ('5.8', 'Mac'): {'url': 'https://releases.example/kismet-mac.zip', 'sha256': 'a' * 64, 'size': 100},
    ('5.8', 'Win64'): {'url': 'https://releases.example/kismet-win.zip', 'sha256': 'b' * 64, 'size': 110},
}


def manifest(version=VERSION, archives=ARCHIVES):
    return json.dumps({'latest': {'version': version, 'assets': [
        {'engine': engine, 'platform': platform, **archive}
        for (engine, platform), archive in archives.items()
    ]}})


def route(engine, platform):
    return f'/api/v1/download?version={VERSION}&amp;engine={engine}&amp;platform={platform}'


def download_page(version=VERSION, archives=ARCHIVES, links=None):
    links = links or {key: archive['url'] for key, archive in archives.items()}
    rows = ''.join(
        f'<div><a href="{links[key]}">Download</a>'
        f'<p>SHA-256: <code>{archive["sha256"]}</code></p></div>'
        for key, archive in archives.items()
    )
    return (f'<main><div><button aria-expanded="true"><span>v<!-- -->{version}</span>'
            f'<span>Latest</span></button><div>{rows}</div></div></main>')


def installer_path(engine, platform):
    return f'{API}?format=text&channel=stable&engine={engine}&platform={platform}&client=release-verifier'


def responses():
    result = {API: manifest(), '/download': download_page()}
    for (engine, platform), archive in ARCHIVES.items():
        result[installer_path(engine, platform)] = (
            f'{VERSION}\n{archive["url"]}\n{archive["size"]}\n{archive["sha256"]}\n'
        )
    return result


class LiveReleaseTests(unittest.TestCase):
    def test_checks_the_page_json_and_each_installer_path(self):
        served = responses()
        fetch = Mock(side_effect=served.__getitem__)
        check.verify_release(VERSION, ARCHIVES, fetch)
        self.assertCountEqual([call.args[0] for call in fetch.call_args_list], served)

    def test_stale_download_page_fails_even_if_new_version_is_in_embedded_data(self):
        served = responses()
        served['/download'] = download_page('0.10.1') + '<script>const cached = "v0.10.2 Latest"</script>'
        with self.assertRaisesRegex(ValueError, r'Download page.*v0\.10\.2.*v0\.10\.1'):
            check.verify_release(VERSION, ARCHIVES, served.__getitem__)

    def test_download_checksums_must_match_their_own_archive(self):
        served = responses()
        swapped = {key: {**archive, 'sha256': 'b' * 64 if key[1] == 'Mac' else 'a' * 64}
                   for key, archive in ARCHIVES.items()}
        served['/download'] = download_page(archives=swapped)
        with self.assertRaisesRegex(ValueError, r'Download page.*5\.8 Mac.*sha256'):
            check.verify_release(VERSION, ARCHIVES, served.__getitem__)

    def test_json_requires_all_installer_variants(self):
        served = responses()
        served[API] = manifest(archives={('5.8', 'Mac'): ARCHIVES[('5.8', 'Mac')]})
        with self.assertRaisesRegex(ValueError, r'JSON installer manifest.*5\.8 Win64'):
            check.verify_release(VERSION, ARCHIVES, served.__getitem__)

    def test_text_manifest_reports_an_incorrect_byte_size(self):
        served = responses()
        path = installer_path('5.8', 'Win64')
        served[path] = served[path].replace('\n110\n', '\n109\n')
        with self.assertRaisesRegex(ValueError, r'Text installer manifest.*5\.8 Win64.*size.*110.*109'):
            check.verify_release(VERSION, ARCHIVES, served.__getitem__)

    def route_responses(self):
        served = responses()
        served['/download'] = download_page(links={key: route(*key) for key in ARCHIVES})
        redirects = {route(*key).replace('&amp;', '&'): archive['url'] for key, archive in ARCHIVES.items()}
        return served, redirects

    def test_route_links_are_checked_through_their_redirect(self):
        served, redirects = self.route_responses()
        resolve = Mock(side_effect=redirects.__getitem__)
        check.verify_release(VERSION, ARCHIVES, served.__getitem__, resolve)
        self.assertCountEqual([call.args[0] for call in resolve.call_args_list], redirects)

    def test_route_link_redirecting_to_the_wrong_archive_fails(self):
        served, redirects = self.route_responses()
        mac, win = (route(*key).replace('&amp;', '&') for key in ARCHIVES)
        redirects[mac], redirects[win] = redirects[win], redirects[mac]
        with self.assertRaisesRegex(ValueError, r'Download page.*sha256'):
            check.verify_release(VERSION, ARCHIVES, served.__getitem__, redirects.__getitem__)

    def test_route_link_without_a_redirect_fails(self):
        served, redirects = self.route_responses()
        with self.assertRaisesRegex(ValueError, r'does not redirect'):
            check.verify_release(VERSION, ARCHIVES, served.__getitem__, lambda path: None)

    def test_route_links_need_a_resolver(self):
        served, _ = self.route_responses()
        with self.assertRaisesRegex(ValueError, r'needs redirect resolution'):
            check.verify_release(VERSION, ARCHIVES, served.__getitem__)

    def test_wait_rechecks_after_stale_response(self):
        verify = Mock(side_effect=[ValueError('previous version'), None])
        with patch.object(check.time, 'monotonic', side_effect=[0, 5, 20]), patch.object(check.time, 'sleep') as sleep:
            check.wait_for_release(verify, timeout=30)
        self.assertEqual(verify.call_count, 2)
        sleep.assert_called_once_with(15)

    def test_wait_reports_the_last_mismatch_at_the_deadline(self):
        verify = Mock(side_effect=[ValueError('old version'), ValueError('wrong checksum')])
        with patch.object(check.time, 'monotonic', side_effect=[0, 5, 20, 30]), patch.object(check.time, 'sleep'):
            with self.assertRaisesRegex(RuntimeError, 'wrong checksum'):
                check.wait_for_release(verify, timeout=30)

    def test_wait_starts_no_new_check_once_the_deadline_passes(self):
        verify = Mock(side_effect=ValueError('previous version'))
        with patch.object(check.time, 'monotonic', side_effect=[0, 29, 30]), patch.object(check.time, 'sleep'):
            with self.assertRaisesRegex(RuntimeError, 'previous version'):
                check.wait_for_release(verify, timeout=30)
        verify.assert_called_once()
