package app.organicmaps.routing;

import android.app.Dialog;
import android.os.Bundle;
import android.view.View;
import android.widget.ArrayAdapter;
import android.widget.ListView;
import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.appcompat.app.AlertDialog;
import androidx.fragment.app.DialogFragment;
import androidx.fragment.app.FragmentActivity;
import app.organicmaps.R;
import app.organicmaps.sdk.bookmarks.data.MapObject;
import app.organicmaps.sdk.routing.RoutingController;
import app.organicmaps.sdk.search.SearchEngine;
import app.organicmaps.sdk.search.SearchResult;
import app.organicmaps.sdk.util.Language;
import app.organicmaps.sdk.util.StringUtils;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import java.util.ArrayList;

public final class RouteStopSearchDialog extends DialogFragment implements SearchEngine.RouteStopListener
{
  private static final String TAG = "route_stop_search";
  private static final String SELECTED_CATEGORY = "route_stop_category";
  private static final int[] CATEGORIES = {R.string.category_fuel, R.string.category_eat, R.string.category_toilet};

  private int mCategory = -1;
  private long mTimestamp;
  private SearchResult[] mStops = new SearchResult[0];
  private ArrayAdapter<String> mRows;
  private ListView mList;

  public static boolean isAvailable()
  {
    var routing = RoutingController.get();
    return (routing.isPlanning() || routing.isNavigating()) && routing.isBuilt() && !routing.isBuilding()
 && !routing.isTransitType() && !routing.isRulerRouterType() && !routing.isFollowingTrack();
  }

  public static void show(@NonNull FragmentActivity activity)
  {
    var manager = activity.getSupportFragmentManager();
    if (manager.isStateSaved() || manager.findFragmentByTag(TAG) != null)
      return;
    new RouteStopSearchDialog().showNow(manager, TAG);
  }

  @NonNull
  @Override
  public Dialog onCreateDialog(@Nullable Bundle savedInstanceState)
  {
    if (savedInstanceState != null)
      mCategory = savedInstanceState.getInt(SELECTED_CATEGORY, -1);
    mRows = new ArrayAdapter<>(requireContext(), android.R.layout.simple_list_item_1, new ArrayList<>());
    mList = new ListView(requireContext());
    mList.setAdapter(mRows);
    mList.setOnItemClickListener((parent, row, position, id) -> {
      if (mCategory == -1)
      {
        mCategory = position;
        search();
      }
      else if (position < mStops.length)
        chooseStop(mStops[position]);
    });

    return new MaterialAlertDialogBuilder(requireContext(), R.style.MwmTheme_AlertDialog)
        .setTitle(R.string.trip_route_stops)
        .setView(mList)
        .setNeutralButton(R.string.trip_route_stop_categories, null)
        .setNegativeButton(R.string.cancel, null)
        .create();
  }

  @Override
  public void onStart()
  {
    super.onStart();
    var dialog = (AlertDialog) requireDialog();
    dialog.getButton(AlertDialog.BUTTON_NEUTRAL).setOnClickListener(v -> showCategories());
    SearchEngine.INSTANCE.addRouteStopListener(this);
    if (mCategory == -1)
      showCategories();
    else
      search();
  }

  @Override
  public void onStop()
  {
    cancelSearch();
    SearchEngine.INSTANCE.removeRouteStopListener(this);
    super.onStop();
  }

  @Override
  public void onSaveInstanceState(@NonNull Bundle state)
  {
    super.onSaveInstanceState(state);
    state.putInt(SELECTED_CATEGORY, mCategory);
  }

  private void cancelSearch()
  {
    if (mTimestamp != 0)
      SearchEngine.INSTANCE.cancelRouteStopSearch(mTimestamp);
    mTimestamp = 0;
  }

  private void showCategories()
  {
    cancelSearch();
    mCategory = -1;
    mRows.clear();
    for (int category : CATEGORIES)
      mRows.add(getString(category));
    setCategoryButtonVisible(false);
  }

  private void search()
  {
    cancelSearch();
    mStops = new SearchResult[0];
    showMessage(R.string.trip_route_stop_searching);
    setCategoryButtonVisible(true);
    mTimestamp = System.nanoTime();
    if (!SearchEngine.INSTANCE.searchRouteStops(getString(CATEGORIES[mCategory]) + " ", Language.getDefaultLocale(),
                                                mTimestamp))
      showMessage(R.string.trip_route_stop_unavailable);
  }

  private void setCategoryButtonVisible(boolean visible)
  {
    ((AlertDialog) requireDialog())
        .getButton(AlertDialog.BUTTON_NEUTRAL)
        .setVisibility(visible ? View.VISIBLE : View.GONE);
  }

  private void showMessage(int label)
  {
    mRows.clear();
    mRows.add(getString(label));
  }

  @Override
  public void onRouteStopResults(@NonNull SearchResult[] stops, @NonNull double[] metrics, long timestamp)
  {
    if (mTimestamp != timestamp)
      return;
    mStops = stops;
    if (stops.length == 0)
    {
      showMessage(R.string.trip_route_stop_no_results);
      return;
    }
    mRows.clear();
    for (int i = 0; i < stops.length; i++)
    {
      String ahead = StringUtils.nativeFormatDistance(metrics[i * 2]).toString(requireContext());
      long minutes = Math.round(metrics[i * 2 + 1] / 60);
      String summary = getString(R.string.trip_route_stop_distance_detour, ahead, minutes);
      mRows.add(stops[i].getTitle(requireContext()) + "\n" + summary);
    }
  }

  private void chooseStop(@NonNull SearchResult stop)
  {
    if (!isAvailable())
    {
      mStops = new SearchResult[0];
      showMessage(R.string.trip_route_stop_unavailable);
      return;
    }

    String title = stop.getTitle(requireContext());
    new MaterialAlertDialogBuilder(requireContext(), R.style.MwmTheme_AlertDialog)
        .setTitle(title)
        .setPositiveButton(R.string.trip_route_stop_add,
                           (dialog, which) -> {
                             if (!isAvailable())
                             {
                               mStops = new SearchResult[0];
                               showMessage(R.string.trip_route_stop_unavailable);
                               return;
                             }
                             if (!SearchEngine.INSTANCE.isRouteStopSearchCurrent(mTimestamp))
                             {
                               search();
                               return;
                             }
                             var point = MapObject.createMapObject(MapObject.SEARCH, title, stop.description.region,
                                                                   stop.lat, stop.lon);
                             RoutingController.get().addStop(point);
                             dismiss();
                           })
        .setNegativeButton(R.string.cancel, null)
        .show();
  }
}
