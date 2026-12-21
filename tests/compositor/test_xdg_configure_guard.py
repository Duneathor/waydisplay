#!/usr/bin/env python3
"""Regression contracts for wlroots' xdg_surface.initialized precondition.

Run with: python3 tests/compositor/test_xdg_configure_guard.py
This protects the call sites; the Qt smoke test exercises the live protocol.
"""
import pathlib
import re
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]


def function(source, name):
    start = re.search(r'\b' + re.escape(name) + r'\s*\([^;]*?\)\s*\{', source, re.S)
    if not start:
        raise AssertionError(f'missing function {name}')
    depth = 1
    pos = start.end()
    end = pos
    while depth:
        if source[end] == '{':
            depth += 1
        elif source[end] == '}':
            depth -= 1
        end += 1
    return source[pos:end - 1]


class ConfigureGuardTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.scene = (ROOT / 'src/server/wd_scene.c').read_text()
        cls.pointer = (ROOT / 'src/server/wd_pointer.c').read_text()

    def test_popup_scene_waits_for_initialization(self):
        body = function(self.scene, 'popup_commit_tracker_ensure_scene_tree')
        guard, create = body.index('xdg_surface_can_configure(popup->base)'), body.index('wlr_scene_xdg_surface_create(')
        self.assertLess(guard, create)

    def test_popup_first_commit_retries_scene_creation(self):
        body = function(self.scene, 'popup_commit_tracker_handle_commit')
        self.assertIn('xdg_surface_can_configure(state->popup->base)', body)
        self.assertIn('popup_commit_tracker_ensure_scene_tree(state)', body)

    def test_popup_unconstrain_checks_initialized(self):
        body = function(self.scene, 'popup_unconstrain_now')
        self.assertLess(body.index('xdg_surface_can_configure(popup->base)'), body.index('wlr_xdg_popup_unconstrain_from_box('))

    def test_resizing_never_configures_uninitialized_surface(self):
        for name, setter in [('wd_pointer_begin_resize', 'set_resizing'),
                             ('wd_pointer_update_resize', 'set_size'),
                             ('wd_pointer_end_resize', 'set_resizing')]:
            with self.subTest(name=name):
                body = function(self.pointer, name)
                self.assertRegex(body, r'if\s*\([^)]*xdg_surface->initialized[^)]*\)\s*\{\s*wlr_xdg_toplevel_' + setter)


if __name__ == '__main__':
    unittest.main()
