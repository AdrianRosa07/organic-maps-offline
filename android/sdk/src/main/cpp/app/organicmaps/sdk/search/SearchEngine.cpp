#include "app/organicmaps/sdk/Framework.hpp"
#include "app/organicmaps/sdk/platform/AndroidPlatform.hpp"
#include "app/organicmaps/sdk/util/Distance.hpp"

#include "map/bookmarks_search_params.hpp"
#include "map/everywhere_search_params.hpp"
#include "map/place_page_info.hpp"
#include "map/viewport_search_params.hpp"

#include "routing/route.hpp"
#include "routing/router_delegate.hpp"

#include "search/engine.hpp"
#include "search/mode.hpp"
#include "search/result.hpp"

#include "platform/network_policy.hpp"

#include "geometry/distance_on_sphere.hpp"
#include "geometry/mercator.hpp"

#include "base/assert.hpp"
#include "base/logging.hpp"

#include "defines.hpp"

#include <algorithm>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace
{
// This cache is needed only for showing the results on the map (a specific result after click on the list item
// or the viewport update on the search button). Don't use it with another intentions!
search::Results g_results;

// Timestamp of last search query. Results with older stamps are ignored.
jlong g_queryTimestamp;
// Implements 'SearchListener' java interface.
jobject g_javaListener;
jmethodID g_updateResultsId;
jmethodID g_endResultsId;
jmethodID g_routeStopResultsId;
jlong g_routeStopTimestamp = 0;
routing::Route const * g_routeStopRoute = nullptr;
std::weak_ptr<search::ProcessorHandle> g_routeStopSearch;
std::weak_ptr<routing::RouterDelegate> g_routeStopRouting;
double constexpr kRouteStopRadiusM = 1500.0;
// Cached classes and methods to return results.
jclass g_resultClass;
jmethodID g_resultConstructor;
jmethodID g_suggestConstructor;
jclass g_descriptionClass;
jmethodID g_descriptionConstructor;
jclass g_popularityClass;
jmethodID g_popularityConstructor;

// Implements 'MapSearchListener' java interface.
jmethodID g_mapResultsMethod;
jclass g_mapResultClass;
jmethodID g_mapResultCtor;

jmethodID g_updateBookmarksResultsId;
jmethodID g_endBookmarksResultsId;

bool PopularityHasHigherPriority(bool hasPosition, double distanceInMeters)
{
  return !hasPosition || distanceInMeters > search::Result::kPopularityHighPriorityMinDistance;
}

jobject ToJavaResult(search::Result const & result, bool hasPosition, double lat, double lon)
{
  JNIEnv * env = jni::GetEnv();

  jni::TScopedLocalIntArrayRef ranges(env, env->NewIntArray(static_cast<jsize>(result.GetHighlightRangesCount() * 2)));
  jint * rawArr = env->GetIntArrayElements(ranges, nullptr);
  for (size_t i = 0; i < result.GetHighlightRangesCount(); i++)
  {
    auto const & range = result.GetHighlightRange(i);
    rawArr[2 * i] = range.first;
    rawArr[2 * i + 1] = range.second;
  }
  env->ReleaseIntArrayElements(ranges.get(), rawArr, 0);

  jni::TScopedLocalIntArrayRef descRanges(
      env, env->NewIntArray(static_cast<jsize>(result.GetDescHighlightRangesCount() * 2)));
  jint * rawArr2 = env->GetIntArrayElements(descRanges, nullptr);
  for (size_t i = 0; i < result.GetDescHighlightRangesCount(); i++)
  {
    auto const & range = result.GetDescHighlightRange(i);
    rawArr2[2 * i] = range.first;
    rawArr2[2 * i + 1] = range.second;
  }
  env->ReleaseIntArrayElements(descRanges.get(), rawArr2, 0);

  ms::LatLon ll = ms::LatLon::Zero();
  if (result.HasPoint())
    ll = mercator::ToLatLon(result.GetFeatureCenter());

  if (result.IsSuggest())
  {
    jni::TScopedLocalRef name(env, jni::ToJavaString(env, result.GetString()));
    jni::TScopedLocalRef suggest(env, jni::ToJavaString(env, result.GetSuggestionString()));
    return env->NewObject(g_resultClass, g_suggestConstructor, name.get(), suggest.get(), ll.m_lat, ll.m_lon,
                          ranges.get(), descRanges.get());
  }

  platform::Distance distance;
  double distanceInMeters = 0.0;
  if (result.HasPoint() && hasPosition)
  {
    distanceInMeters = ms::DistanceOnEarth(lat, lon, ll.m_lat, ll.m_lon);
    distance = platform::Distance::CreateFormatted(distanceInMeters);
  }

  bool const popularityHasHigherPriority = PopularityHasHigherPriority(hasPosition, distanceInMeters);

  std::string const localizedFeatureType = result.GetLocalizedFeatureType();
  jni::TScopedLocalRef featureType(env, jni::ToJavaString(env, localizedFeatureType));
  jni::TScopedLocalRef address(env, jni::ToJavaString(env, result.GetAddress()));
  jni::TScopedLocalRef dist(env, ToJavaDistance(env, distance));
  jni::TScopedLocalRef description(
      env, jni::ToJavaStringWithSupplementalCharsFix(env, result.GetFeatureDescription(localizedFeatureType)));

  jni::TScopedLocalRef desc(
      env, env->NewObject(g_descriptionClass, g_descriptionConstructor, featureType.get(), address.get(), dist.get(),
                          description.get(), static_cast<jint>(result.IsOpenNow()), result.GetMinutesUntilOpen(),
                          result.GetMinutesUntilClosed(), static_cast<jboolean>(popularityHasHigherPriority)));

  jni::TScopedLocalRef name(env, jni::ToJavaString(env, result.GetString()));
  jni::TScopedLocalRef popularity(env, env->NewObject(g_popularityClass, g_popularityConstructor,
                                                      /// @todo Restore when popularity will be available
                                                      0 /*static_cast<jint>(result.GetRankingInfo().m_popularity)*/));

  return env->NewObject(g_resultClass, g_resultConstructor, name.get(), desc.get(), ll.m_lat, ll.m_lon, ranges.get(),
                        descRanges.get(), popularity.get());
}

struct RouteSearchPoint
{
  m2::PointD m_point;
  double m_distanceM;
};

struct RouteStop
{
  search::Result m_result;
  double m_distanceAheadM;
  double m_distanceFromRouteM;
  double m_detourSec = 0.0;
};

std::vector<RouteSearchPoint> GetUpcomingRoute(routing::Route const & route, bool following)
{
  double constexpr kLookAheadM = 30000.0;
  auto const & points = route.GetPoly().GetPoints();
  auto const & distances = route.GetSegDistanceMeters();
  auto const current = following ? route.GetCurrentIter() : routing::FollowedPolyline::Iter(points.front(), 0);
  double const startM = following ? route.GetCurrentDistanceFromBeginMeters() : 0.0;
  std::vector<RouteSearchPoint> path{{current.m_pt, 0.0}};
  for (size_t i = current.m_ind + 1; i < points.size(); ++i)
  {
    double const aheadM = distances[i - 1] - startM;
    if (aheadM <= path.back().m_distanceM)
      continue;
    if (aheadM >= kLookAheadM)
    {
      auto const & last = path.back();
      double const fraction = (kLookAheadM - last.m_distanceM) / (aheadM - last.m_distanceM);
      path.push_back({mercator::Interpolate(last.m_point, points[i], fraction), kLookAheadM});
      break;
    }
    path.push_back({points[i], aheadM});
  }
  return path;
}

m2::PointD PointAtDistance(std::vector<RouteSearchPoint> const & path, double distanceM)
{
  auto const next = std::lower_bound(path.begin(), path.end(), distanceM,
                                     [](auto const & point, double distance) { return point.m_distanceM < distance; });
  if (next == path.begin())
    return next->m_point;
  if (next == path.end())
    return path.back().m_point;
  auto const & previous = *(next - 1);
  double const fraction = (distanceM - previous.m_distanceM) / (next->m_distanceM - previous.m_distanceM);
  return mercator::Interpolate(previous.m_point, next->m_point, fraction);
}

std::vector<RouteStop> FindRouteStops(search::Results const & results, std::vector<RouteSearchPoint> const & path)
{
  std::vector<RouteStop> stops;
  for (auto const & result : results)
  {
    if (result.GetResultType() != search::Result::Type::Feature)
      continue;
    auto const & point = result.GetFeatureCenter();
    double closestM = kRouteStopRadiusM;
    double aheadM = 0.0;
    bool behind = false;
    for (size_t i = 1; i < path.size(); ++i)
    {
      auto const & a = path[i - 1];
      auto const & b = path[i];
      double const fraction = mercator::SegmentProjectionFraction(a.m_point, b.m_point, point);
      double const distance = mercator::DistanceOnEarth(point, mercator::Interpolate(a.m_point, b.m_point, fraction));
      if (distance >= closestM)
        continue;
      closestM = distance;
      aheadM = a.m_distanceM + fraction * (b.m_distanceM - a.m_distanceM);
      behind = i == 1 && fraction == 0.0 && distance > 20.0;
    }
    if (!behind && closestM < kRouteStopRadiusM)
      stops.push_back({result, aheadM, closestM});
  }

  std::sort(stops.begin(), stops.end(), [](auto const & a, auto const & b)
  {
    // Bound the routing work while giving useful priority to nearby exits.
    return a.m_distanceFromRouteM + a.m_distanceAheadM * 0.05 < b.m_distanceFromRouteM + b.m_distanceAheadM * 0.05;
  });
  if (stops.size() > 10)
    stops.erase(stops.begin() + 10, stops.end());
  return stops;
}

std::optional<double> EstimateTravelTime(routing::IRouter & router, routing::Checkpoints const & checkpoints,
                                         m2::PointD const & direction, routing::RouterDelegate const & delegate)
{
  routing::RoutesResult results;
  if (router.CalculateRoute(checkpoints, direction, false, false, delegate, results) !=
          routing::RouterResultCode::NoError ||
      !results.IsValid())
    return {};
  return results.GetActive().GetTotalTimeSec();
}

void DeliverRouteStops(jlong timestamp, std::vector<RouteStop> const & stops)
{
  JNIEnv * env = jni::GetEnv();
  auto const count = static_cast<jsize>(stops.size());
  jni::TScopedLocalObjectArrayRef results(env, env->NewObjectArray(count, g_resultClass, nullptr));
  auto const metrics = env->NewDoubleArray(count * 2);
  jni::TScopedLocalRef metricsRef(env, metrics);
  for (jsize i = 0; i < count; ++i)
  {
    auto const & stop = stops[i];
    jni::TScopedLocalRef result(env, ToJavaResult(stop.m_result, false, 0.0, 0.0));
    env->SetObjectArrayElement(results.get(), i, result.get());
    jdouble const values[] = {stop.m_distanceAheadM, stop.m_detourSec};
    env->SetDoubleArrayRegion(metrics, i * 2, 2, values);
  }
  env->CallVoidMethod(g_javaListener, g_routeStopResultsId, results.get(), metricsRef.get(), timestamp);
}

void CalculateRouteStops(jlong timestamp, routing::Route const * originalRoute, double originalProgressM,
                         std::vector<RouteSearchPoint> const & path, routing::VehicleType vehicle,
                         routing::RouterDelegate & delegate, search::Results const & results)
{
  auto candidates = FindRouteStops(results, path);
  std::vector<RouteStop> stops;
  if (!candidates.empty() && !delegate.IsCancelled())
  {
    auto const & manager = g_framework->NativeFramework()->GetRoutingManager();
    auto router = manager.CreateRoadRouter(vehicle);
    delegate.SetTimeout(12);
    for (auto & candidate : candidates)
    {
      if (delegate.IsCancelled())
        break;
      double constexpr kAnchorOffsetM = 1500.0;
      double const fromM = std::max(0.0, candidate.m_distanceAheadM - kAnchorOffsetM);
      auto const from = PointAtDistance(path, fromM);
      auto const to = PointAtDistance(path, candidate.m_distanceAheadM + kAnchorOffsetM);
      auto const forward = PointAtDistance(path, fromM + 25.0);
      auto const direction = mercator::NearestWorldCopy(forward, from.x) - from;
      auto const direct = EstimateTravelTime(*router, routing::Checkpoints(from, to), direction, delegate);
      if (!direct || delegate.IsCancelled())
        continue;
      routing::Checkpoints via({from, candidate.m_result.GetFeatureCenter(), to});
      auto const withStop = EstimateTravelTime(*router, via, direction, delegate);
      if (!withStop)
        continue;
      candidate.m_detourSec = std::max(0.0, *withStop - *direct);
      stops.push_back(std::move(candidate));
    }
  }

  std::sort(stops.begin(), stops.end(), [](auto const & a, auto const & b)
  { return std::tie(a.m_detourSec, a.m_distanceAheadM) < std::tie(b.m_detourSec, b.m_distanceAheadM); });
  GetPlatform().RunTask(Platform::Thread::Gui,
                        [timestamp, originalRoute, originalProgressM, stops = std::move(stops)]() mutable
  {
    if (timestamp != g_routeStopTimestamp)
      return;
    auto const & manager = g_framework->NativeFramework()->GetRoutingManager();
    auto const * activeRoute = manager.RoutingSession().GetRoute();
    if (!manager.IsRouteBuilt() || activeRoute != originalRoute)
    {
      DeliverRouteStops(timestamp, {});
      return;
    }

    if (manager.IsRoutingFollowing())
    {
      double const traveledM = std::max(0.0, activeRoute->GetCurrentDistanceFromBeginMeters() - originalProgressM);
      for (auto & stop : stops)
        stop.m_distanceAheadM -= traveledM;
      std::erase_if(stops, [](auto const & stop) { return stop.m_distanceAheadM < 0.0; });
    }
    DeliverRouteStops(timestamp, stops);
  });
}

jobjectArray BuildSearchResults(bool hasPosition, double lat, double lon)
{
  JNIEnv * env = jni::GetEnv();

  auto const count = static_cast<jsize>(g_results.GetCount());
  jobjectArray const jResults = env->NewObjectArray(count, g_resultClass, nullptr);
  for (jsize i = 0; i < count; i++)
  {
    jni::TScopedLocalRef jRes(env, ToJavaResult(g_results[i], hasPosition, lat, lon));
    env->SetObjectArrayElement(jResults, i, jRes.get());
  }
  return jResults;
}

void OnResults(search::Results results, jlong timestamp, bool isMapAndTable, bool hasPosition, double lat, double lon)
{
  // Ignore results from obsolete searches.
  if (g_queryTimestamp > timestamp)
    return;

  JNIEnv * env = jni::GetEnv();

  if (!results.IsEndMarker() || results.IsEndedNormal())
  {
    g_results = std::move(results);
    jni::TScopedLocalObjectArrayRef jResults(env, BuildSearchResults(hasPosition, lat, lon));
    env->CallVoidMethod(g_javaListener, g_updateResultsId, jResults.get(), timestamp);
  }

  if (results.IsEndMarker())
  {
    env->CallVoidMethod(g_javaListener, g_endResultsId, timestamp);
    if (isMapAndTable && results.IsEndedNormal())
      g_framework->NativeFramework()->GetSearchAPI().PokeSearchInViewport();
  }
}

jobjectArray BuildJavaMapResults(std::vector<storage::DownloaderSearchResult> const & results)
{
  JNIEnv * env = jni::GetEnv();

  auto const count = static_cast<jsize>(results.size());
  jobjectArray const res = env->NewObjectArray(count, g_mapResultClass, nullptr);
  for (jsize i = 0; i < count; i++)
  {
    jni::TScopedLocalRef country(env, jni::ToJavaString(env, results[i].m_countryId));
    jni::TScopedLocalRef matched(env, jni::ToJavaString(env, results[i].m_matchedName));
    jni::TScopedLocalRef item(env, env->NewObject(g_mapResultClass, g_mapResultCtor, country.get(), matched.get()));
    env->SetObjectArrayElement(res, i, item.get());
  }

  return res;
}

void OnMapSearchResults(storage::DownloaderSearchResults const & results, long long timestamp)
{
  // Ignore results from obsolete searches.
  if (g_queryTimestamp > timestamp)
    return;

  JNIEnv * env = jni::GetEnv();
  jni::TScopedLocalObjectArrayRef jResults(env, BuildJavaMapResults(results.m_results));
  env->CallVoidMethod(g_javaListener, g_mapResultsMethod, jResults.get(), static_cast<jlong>(timestamp),
                      results.m_endMarker);
}

void OnBookmarksSearchResults(search::BookmarksSearchParams::Results results,
                              search::BookmarksSearchParams::Status status, long long timestamp)
{
  // Ignore results from obsolete searches.
  if (g_queryTimestamp > timestamp)
    return;

  JNIEnv * env = jni::GetEnv();

  g_framework->NativeFramework()->GetBookmarkManager().FilterInvalidBookmarks(results);
  jni::ScopedLocalRef<jlongArray> jResults(env, env->NewLongArray(static_cast<jsize>(results.size())));
  std::vector<jlong> const tmp(results.cbegin(), results.cend());
  env->SetLongArrayRegion(jResults.get(), 0, static_cast<jsize>(tmp.size()), tmp.data());

  auto const method = (status == search::BookmarksSearchParams::Status::InProgress) ? g_updateBookmarksResultsId
                                                                                    : g_endBookmarksResultsId;

  env->CallVoidMethod(g_javaListener, method, jResults.get(), static_cast<jlong>(timestamp));
}

}  // namespace

extern "C"
{
JNIEXPORT void Java_app_organicmaps_sdk_search_SearchEngine_nativeInit(JNIEnv * env, jobject thiz)
{
  g_javaListener = env->NewGlobalRef(thiz);
  // public void onResultsUpdate(@NonNull SearchResult[] results, long timestamp)
  g_updateResultsId =
      jni::GetMethodID(env, g_javaListener, "onResultsUpdate", "([Lapp/organicmaps/sdk/search/SearchResult;J)V");
  // public void onResultsEnd(long timestamp)
  g_endResultsId = jni::GetMethodID(env, g_javaListener, "onResultsEnd", "(J)V");
  g_routeStopResultsId =
      jni::GetMethodID(env, g_javaListener, "onRouteStopResults", "([Lapp/organicmaps/sdk/search/SearchResult;[DJ)V");
  g_resultClass = jni::GetGlobalClassRef(env, "app/organicmaps/sdk/search/SearchResult");
  g_resultConstructor =
      jni::GetConstructorID(env, g_resultClass,
                            "(Ljava/lang/String;Lapp/organicmaps/sdk/search/SearchResult$Description;DD[I[I"
                            "Lapp/organicmaps/sdk/search/Popularity;)V");
  g_suggestConstructor = jni::GetConstructorID(env, g_resultClass, "(Ljava/lang/String;Ljava/lang/String;DD[I[I)V");
  g_descriptionClass = jni::GetGlobalClassRef(env, "app/organicmaps/sdk/search/SearchResult$Description");
  /*
      Description(String featureType, String region, Distance distance,
                  String description, int openNow, int minutesUntilOpen, int minutesUntilClosed,
                  boolean hasPopularityHigherPriority)
  */
  g_descriptionConstructor =
      jni::GetConstructorID(env, g_descriptionClass,
                            "(Ljava/lang/String;Ljava/lang/String;Lapp/organicmaps/sdk/util/Distance;"
                            "Ljava/lang/String;IIIZ)V");

  g_popularityClass = jni::GetGlobalClassRef(env, "app/organicmaps/sdk/search/Popularity");
  g_popularityConstructor = jni::GetConstructorID(env, g_popularityClass, "(I)V");

  g_mapResultsMethod = jni::GetMethodID(env, g_javaListener, "onMapSearchResults",
                                        "([Lapp/organicmaps/sdk/search/MapSearchListener$Result;JZ)V");
  g_mapResultClass = jni::GetGlobalClassRef(env, "app/organicmaps/sdk/search/MapSearchListener$Result");
  g_mapResultCtor = jni::GetConstructorID(env, g_mapResultClass, "(Ljava/lang/String;Ljava/lang/String;)V");

  g_updateBookmarksResultsId = jni::GetMethodID(env, g_javaListener, "onBookmarkSearchResultsUpdate", "([JJ)V");
  g_endBookmarksResultsId = jni::GetMethodID(env, g_javaListener, "onBookmarkSearchResultsEnd", "([JJ)V");
}

JNIEXPORT void Java_app_organicmaps_sdk_search_SearchEngine_nativeCancelRouteStopSearch(JNIEnv *, jclass,
                                                                                        jlong timestamp)
{
  if (g_routeStopTimestamp != timestamp)
    return;
  g_routeStopTimestamp = 0;
  g_routeStopRoute = nullptr;
  if (auto search = g_routeStopSearch.lock())
    search->Cancel();
  if (auto routing = g_routeStopRouting.lock())
    routing->Cancel();
}

JNIEXPORT jboolean Java_app_organicmaps_sdk_search_SearchEngine_nativeIsRouteStopSearchCurrent(JNIEnv *, jclass,
                                                                                               jlong timestamp)
{
  auto const & manager = g_framework->NativeFramework()->GetRoutingManager();
  return timestamp != 0 && g_routeStopTimestamp == timestamp && manager.IsRouteBuilt() &&
         manager.RoutingSession().GetRoute() == g_routeStopRoute;
}

JNIEXPORT jboolean Java_app_organicmaps_sdk_search_SearchEngine_nativeRunRouteStopSearch(JNIEnv * env, jclass clazz,
                                                                                         jbyteArray query,
                                                                                         jstring locale,
                                                                                         jlong timestamp)
{
  Java_app_organicmaps_sdk_search_SearchEngine_nativeCancelRouteStopSearch(env, clazz, g_routeStopTimestamp);
  auto & framework = *g_framework->NativeFramework();
  auto const & manager = framework.GetRoutingManager();
  if (!manager.IsRouteBuilt() || manager.IsFollowingTrack() || manager.GetRouter() == routing::RouterType::Transit ||
      manager.GetRouter() == routing::RouterType::Ruler)
    return JNI_FALSE;

  auto const * route = manager.RoutingSession().GetRoute();
  if (!route || !route->IsValid() || !route->GetRoadRoutingPreferences())
    return JNI_FALSE;

  bool const following = manager.IsRoutingFollowing();
  double const progressM = following ? route->GetCurrentDistanceFromBeginMeters() : 0.0;
  auto path = GetUpcomingRoute(*route, following);
  if (path.size() < 2)
    return JNI_FALSE;

  m2::RectD viewport;
  double const refX = path.front().m_point.x;
  for (auto const & entry : path)
    viewport.Add(
        mercator::RectByCenterXYAndSizeInMeters(mercator::NearestWorldCopy(entry.m_point, refX), kRouteStopRadiusM));

  auto const & preferences = *route->GetRoadRoutingPreferences();
  auto delegate = std::make_shared<routing::RouterDelegate>(preferences.m_avoidances);
  search::SearchParams params;
  params.m_query = jni::ToNativeString(env, query);
  params.m_inputLocale = jni::ToNativeString(env, locale);
  params.m_mode = search::Mode::Viewport;
  params.m_viewport = mercator::WrapRectX(viewport);
  params.m_position = path.front().m_point;
  params.m_maxNumResults = search::SearchParams::kDefaultNumResultsInViewport;
  params.m_categorialRequest = true;
  params.m_needAddress = true;
  params.m_onResults = [timestamp, route, progressM, path = std::move(path), vehicle = preferences.m_vehicleType,
                        delegate](search::Results const & results)
  {
    if (!results.IsEndedNormal() || delegate->IsCancelled())
      return;
    GetPlatform().RunTask(Platform::Thread::Background,
                          [timestamp, route, progressM, path, vehicle, delegate, results]()
    { CalculateRouteStops(timestamp, route, progressM, path, vehicle, *delegate, results); });
  };

  g_routeStopTimestamp = timestamp;
  g_routeStopRoute = route;
  g_routeStopRouting = delegate;
  g_routeStopSearch = framework.GetSearchAPI().GetEngine().Search(std::move(params));
  return JNI_TRUE;
}

JNIEXPORT jboolean Java_app_organicmaps_sdk_search_SearchEngine_nativeRunSearch(JNIEnv * env, jclass clazz,
                                                                                jbyteArray bytes, jboolean isCategory,
                                                                                jstring lang, jlong timestamp,
                                                                                jboolean hasPosition, jdouble lat,
                                                                                jdouble lon)
{
  search::EverywhereSearchParams params{
      jni::ToNativeString(env, bytes),
      jni::ToNativeString(env, lang),
      {},  // default timeout
      static_cast<bool>(isCategory),
      std::bind(&OnResults, std::placeholders::_1, timestamp, false, hasPosition, lat, lon)};
  bool const searchStarted = g_framework->NativeFramework()->GetSearchAPI().SearchEverywhere(std::move(params));
  if (searchStarted)
    g_queryTimestamp = timestamp;
  return searchStarted;
}

JNIEXPORT jboolean Java_app_organicmaps_sdk_search_SearchEngine_nativeRunInteractiveSearch(
    JNIEnv * env, jclass clazz, jbyteArray bytes, jboolean isCategory, jstring lang, jlong timestamp,
    jboolean isMapAndTable, jboolean hasPosition, jdouble lat, jdouble lon)
{
  search::ViewportSearchParams vparams{
      jni::ToNativeString(env, bytes),
      jni::ToNativeString(env, lang),
      {},  // Default timeout
      static_cast<bool>(isCategory),
      {},  // Empty m_onStarted callback
      {},  // Empty m_onCompleted callback
  };

  // TODO (@alexzatsepin): set up vparams.m_onCompleted here and use
  // HotelsClassifier for hotel queries detection.
  // Don't move vparams here, because it's used below.
  g_framework->NativeFramework()->GetSearchAPI().SearchInViewport(vparams);

  if (isMapAndTable)
  {
    search::EverywhereSearchParams eparams{
        std::move(vparams.m_query),
        std::move(vparams.m_inputLocale),
        {},  // default timeout
        static_cast<bool>(isCategory),
        std::bind(&OnResults, std::placeholders::_1, timestamp, isMapAndTable, hasPosition, lat, lon)};

    if (g_framework->NativeFramework()->GetSearchAPI().SearchEverywhere(std::move(eparams)))
    {
      g_queryTimestamp = timestamp;
      return JNI_TRUE;
    }
    return JNI_FALSE;
  }

  // Viewport-only search (isMapAndTable == false): always considered started.
  return JNI_TRUE;
}

JNIEXPORT void Java_app_organicmaps_sdk_search_SearchEngine_nativeRunSearchMaps(JNIEnv * env, jclass clazz,
                                                                                jbyteArray bytes, jstring lang,
                                                                                jlong timestamp)
{
  storage::DownloaderSearchParams params{jni::ToNativeString(env, bytes), jni::ToNativeString(env, lang),
                                         std::bind(&OnMapSearchResults, std::placeholders::_1, timestamp)};

  if (g_framework->NativeFramework()->GetSearchAPI().SearchInDownloader(std::move(params)))
    g_queryTimestamp = timestamp;
}

JNIEXPORT jboolean Java_app_organicmaps_sdk_search_SearchEngine_nativeRunSearchInBookmarks(JNIEnv * env, jclass clazz,
                                                                                           jbyteArray query,
                                                                                           jlong catId, jlong timestamp)
{
  search::BookmarksSearchParams params{
      jni::ToNativeString(env, query), static_cast<kml::MarkGroupId>(catId),
      std::bind(&OnBookmarksSearchResults, std::placeholders::_1, std::placeholders::_2, timestamp)};

  bool const searchStarted = g_framework->NativeFramework()->GetSearchAPI().SearchInBookmarks(std::move(params));
  if (searchStarted)
    g_queryTimestamp = timestamp;
  return searchStarted;
}

JNIEXPORT void Java_app_organicmaps_sdk_search_SearchEngine_nativeShowResult(JNIEnv * env, jclass clazz, jint index)
{
  if (index < 0 || index >= static_cast<jint>(g_results.GetCount()))
    return;
  g_framework->NativeFramework()->ShowSearchResult(g_results[index]);
}

JNIEXPORT void Java_app_organicmaps_sdk_search_SearchEngine_nativeSelectResult(JNIEnv * env, jclass clazz, jint index)
{
  if (index < 0 || index >= static_cast<jint>(g_results.GetCount()))
    return;
  g_framework->NativeFramework()->SelectSearchResult(g_results[index], true /* animation */);
}

JNIEXPORT void Java_app_organicmaps_sdk_search_SearchEngine_nativeUpdateViewportWithLastResults(JNIEnv * env,
                                                                                                jclass clazz)
{
  g_framework->NativeFramework()->UpdateViewport(g_results);
}

JNIEXPORT void Java_app_organicmaps_sdk_search_SearchEngine_nativeCancelInteractiveSearch(JNIEnv * env, jclass clazz)
{
  g_framework->NativeFramework()->GetSearchAPI().CancelSearch(search::Mode::Viewport);
}

JNIEXPORT void Java_app_organicmaps_sdk_search_SearchEngine_nativeCancelAllSearches(JNIEnv * env, jclass clazz)
{
  g_framework->NativeFramework()->GetSearchAPI().CancelAllSearches();
}
}  // extern "C"
