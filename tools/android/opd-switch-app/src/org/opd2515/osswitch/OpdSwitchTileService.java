// SPDX-License-Identifier: BSD-2-Clause-Patent
// Quick Settings Tile for 1-tap access to 0-button Android -> macOS switching from ColorOS control center.

package org.opd2515.osswitch;

import android.app.PendingIntent;
import android.content.Intent;
import android.os.Build;
import android.service.quicksettings.Tile;
import android.service.quicksettings.TileService;

public final class OpdSwitchTileService extends TileService {
    @Override
    public void onStartListening() {
        super.onStartListening();
        Tile tile = getQsTile();
        if (tile != null) {
            tile.setState(Tile.STATE_INACTIVE);
            tile.setSubtitle("0 按键直切");
            tile.updateTile();
        }
    }

    @Override
    public void onClick() {
        super.onClick();
        unlockAndRun(() -> {
            Intent intent = new Intent(this, MainActivity.class);
            intent.setAction(OpdSwitchCore.ACTION_PROMPT_MACOS);
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP | Intent.FLAG_ACTIVITY_CLEAR_TOP);
            if (Build.VERSION.SDK_INT >= 34) {
                PendingIntent pi = PendingIntent.getActivity(
                        this,
                        1001,
                        intent,
                        PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE
                );
                startActivityAndCollapse(pi);
            } else {
                startActivityAndCollapseLegacy(intent);
            }
        });
    }

    @SuppressWarnings("deprecation")
    private void startActivityAndCollapseLegacy(Intent intent) {
        startActivityAndCollapse(intent);
    }
}
