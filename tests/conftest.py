"""Shared fixtures."""
from unittest.mock import patch

import pytest


@pytest.fixture(autouse=True)
def auto_enable_custom_integrations(enable_custom_integrations):
    """Let Home Assistant load the integration from custom_components/."""
    yield


@pytest.fixture
def expected_lingering_timers() -> bool:
    """Home Assistant's own MQTT client leaves a periodic timer behind in tests; that is not ours."""
    return True


@pytest.fixture(autouse=True)
def no_github_release_check():
    """The update entity asks GitHub for the latest release; tests never go online."""
    with patch("custom_components.esp_wifi2bt.update.async_fetch_github_release", return_value=None):
        yield
