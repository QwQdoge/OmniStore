import aiohttp
import asyncio
import json
import os
import time
from pathlib import Path
from typing import List, Dict, Any, Optional
from core.habit_tracker import HabitTracker

class RecommendationManager:
    def __init__(self, session: aiohttp.ClientSession, habit_tracker: HabitTracker = None, backend=None,
                 application_catalog_path: Optional[Path] = None):
        self.session = session
        self.habit_tracker = habit_tracker or HabitTracker()
        self.backend = backend
        self.flathub_popular_url = "https://flathub.org/api/v2/collection/popular"
        self.flathub_trending_url = "https://flathub.org/api/v2/collection/trending"
        from core.platform_paths import cache_dir
        self.cache_dir = cache_dir()
        self.cache_path = self.cache_dir / "recommendations.json"
        self.metadata_cache_path = self.cache_dir / "metadata_cache.json"
        self.featured_config_path = Path(__file__).with_name("featured_apps.json")
        self.application_catalog_path = application_catalog_path or Path(
            "/usr/share/meo-release/application-catalog.json"
        )
        self._metadata_cache = self._load_metadata_cache()
        # ⚡ Optimization: flags for coalesced saving
        self._is_saving = False
        self._needs_another_save = False
        # ⚡ Optimization: track ongoing async tasks to deduplicate concurrent requests
        self._pending_tasks = {}
        self._recommendations_task = None
        self.cache_version = 2
        self.cache_ttl_seconds = 3600

    def _load_metadata_cache(self) -> Dict[str, Any]:
        """Load metadata cache from disk"""
        default_structure = {"app_details": {}, "name_mapping": {}, "category_apps": {}}
        if not self.metadata_cache_path.exists():
            return default_structure
        try:
            with open(self.metadata_cache_path, "r", encoding="utf-8") as f:
                cache = json.load(f)
                if not isinstance(cache, dict):
                    return default_structure
                # Ensure all required keys exist
                for key, val in default_structure.items():
                    if key not in cache or not isinstance(cache[key], dict):
                        cache[key] = val
                return cache
        except Exception:
            return default_structure

    async def _save_metadata_cache(self):
        """Save metadata cache to disk asynchronously with coalescing"""
        if self._is_saving:
            self._needs_another_save = True
            return

        self._is_saving = True
        self._needs_another_save = False

        try:
            self.cache_dir.mkdir(parents=True, exist_ok=True)

            # Use run_in_executor to avoid blocking the event loop with synchronous file I/O
            def _write(data_snapshot):
                # Atomically write using a temporary file
                tmp_path = self.metadata_cache_path.with_suffix(".tmp")
                with open(tmp_path, "w", encoding="utf-8") as f:
                    json.dump(data_snapshot, f, ensure_ascii=False)
                tmp_path.replace(self.metadata_cache_path)

            # ⚡ Snapshot the data to avoid "dict changed size" during JSON serialization in the executor
            # We use a deeper snapshot for the inner dictionaries as well.
            data_snapshot = {
                "app_details": {k: v.copy() if isinstance(v, dict) else v for k, v in self._metadata_cache.get("app_details", {}).items()},
                "name_mapping": {k: v.copy() if isinstance(v, dict) else v for k, v in self._metadata_cache.get("name_mapping", {}).items()},
                "category_apps": {k: v.copy() if isinstance(v, dict) else v for k, v in self._metadata_cache.get("category_apps", {}).items()}
            }

            await asyncio.get_event_loop().run_in_executor(None, _write, data_snapshot)
        except Exception as e:
            import sys
            sys.stderr.write(f"[RecommendationManager] Metadata Cache Save Error: {e}\n")
        finally:
            self._is_saving = False
            if self._needs_another_save:
                # Schedule another save if needed
                if self.backend:
                    self.backend.create_task(self._save_metadata_cache())
                else:
                    asyncio.create_task(self._save_metadata_cache())

    async def _safe_print_error(self, msg: str):
        import sys
        sys.stderr.write(f"{msg}\n")

    def _featured_apps(self) -> List[Dict[str, Any]]:
        """Repository-owned editorial picks. These never depend on network or AI."""
        try:
            entries = None
            if self.application_catalog_path.is_file():
                system_catalog = json.loads(self.application_catalog_path.read_text(encoding="utf-8"))
                if system_catalog.get("schemaVersion") != 1:
                    raise ValueError("unsupported system application catalog")
                entries = []
                for application in system_catalog.get("applications", []):
                    store = application.get("store", {})
                    if not store.get("featured", False):
                        continue
                    entries.append({
                        "id": store.get("id", application.get("id")),
                        "source": store.get("source", "Flatpak"),
                        "name": application.get("name"),
                        "description": application.get("summary", ""),
                        "order": store.get("order", 0),
                    })
            if entries is None:
                entries = json.loads(self.featured_config_path.read_text(encoding="utf-8"))
            if not isinstance(entries, list):
                raise ValueError("featured configuration must be a list")
            seen = set()
            apps = []
            for entry in sorted(entries, key=lambda item: item.get("order", 0)):
                app_id = entry.get("id")
                if not app_id or app_id in seen:
                    continue
                seen.add(app_id)
                source = entry.get("source", "Flatpak")
                fallback_icons = {
                    "org.mozilla.firefox": "firefox",
                    "org.libreoffice.LibreOffice": "libreoffice-startcenter",
                    "org.videolan.VLC": "vlc",
                    "org.gimp.GIMP": "gimp",
                    "org.blender.Blender": "blender",
                    "org.kde.krita": "krita",
                    "com.obsproject.Studio": "com.obsproject.Studio",
                    "com.visualstudio.code": "visual-studio-code",
                }
                icon = entry.get("icon") or fallback_icons.get(app_id, "")
                apps.append({"id": app_id, "name": entry.get("name", app_id),
                             "description": entry.get("description", ""), "source": source,
                             "primary_source": source, "version": "N/A", "installed": False,
                             "icon": icon,
                             "variants": [{"id": app_id, "source": source, "version": "N/A"}],
                             "screenshots": []})
            return apps
        except Exception as error:
            import sys
            sys.stderr.write(f"[RecommendationManager] Featured configuration error: {error}\\n")
            return []

    def _compose_recommendations(self, dynamic: Optional[Dict[str, List[Dict]]]) -> Dict[str, List[Dict]]:
        dynamic = dynamic or {}
        featured = list(dynamic.get("featured", [])) if dynamic.get("featured") else self._featured_apps()
        return {"featured": featured, "trending": list(dynamic.get("trending", [])),
                "for_you": list(dynamic.get("for_you", []))}

    async def _load_cache(self, include_expired: bool = False) -> Optional[Dict[str, List[Dict]]]:
        """Load versioned dynamic recommendations, optionally retaining stale data for fallback."""
        if not self.cache_path.exists():
            return None
        try:
            def _read_cache():
                with open(self.cache_path, "r", encoding="utf-8") as f:
                    return f.read()
            content = await asyncio.get_event_loop().run_in_executor(None, _read_cache)
            data = json.loads(content)
            if data.get("version") != self.cache_version:
                return None
            recommendations = data.get("recommendations")
            if not isinstance(recommendations, dict):
                return None
            if include_expired or time.time() - data.get("timestamp", 0) < self.cache_ttl_seconds:
                return recommendations
        except Exception:
            pass
        return None

    async def _save_cache(self, recommendations: Dict[str, List[Dict]]):
        """Save recommendations to cache"""
        try:
            self.cache_dir.mkdir(parents=True, exist_ok=True)
            # Only dynamic sections are cached. Featured is always read from source control.
            content = json.dumps({
                "version": self.cache_version,
                "timestamp": time.time(),
                "recommendations": recommendations
            }, ensure_ascii=False)
            def _write_cache():
                tmp_path = self.cache_path.with_suffix(".tmp")
                with open(tmp_path, "w", encoding="utf-8") as f:
                    f.write(content)
                tmp_path.replace(self.cache_path)
            await asyncio.get_event_loop().run_in_executor(None, _write_cache)
        except Exception as e:
            import sys
            sys.stderr.write(f"[RecommendationManager] Cache Save Error: {e}\n")

    async def _fetch_collection(self, url: str) -> List[Dict]:
        """Fetch a collection of apps from Flathub"""
        try:
            # Flathub V2 API requires specific headers sometimes
            headers = {
                "Accept": "application/json",
                "User-Agent": "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) OmniStore/0.1.0"
            }
            async with self.session.get(url, timeout=15, headers=headers) as resp:
                if resp.status == 200:
                    data = await resp.json()
                    hits = data.get("hits", [])
                    apps = []
                    for app in hits:
                        if not isinstance(app, dict): continue
                        apps.append({
                            "name": app.get("name", "Unknown"),
                            "id": app.get("app_id"),
                            "description": app.get("summary", ""),
                            "source": "Flatpak",
                            "icon": app.get("iconDesktopUrl") or app.get("iconMobileUrl"),
                            "installed": False,
                            "primary_source": "Flatpak",
                            "version": "N/A",
                            "variants": [{"source": "Flatpak", "version": "N/A"}]
                        })
                    return apps
        except Exception as e:
            import sys
            sys.stderr.write(f"[RecommendationManager] Collection Fetch Error ({url}): {e}\n")
        return []

    async def get_recommendations(self, force_refresh: bool = False, sources: List = None) -> Dict[str, List[Dict]]:
        """Return instant editorial picks and refresh dynamic sections at most once."""
        cached = await self._load_cache()
        if cached and not force_refresh:
            return self._compose_recommendations(cached)
        stale = await self._load_cache(include_expired=True)
        if self._recommendations_task:
            return self._compose_recommendations(await self._recommendations_task)
        factory = self.backend.create_task if self.backend else asyncio.create_task
        self._recommendations_task = factory(self._fetch_dynamic_recommendations(sources, stale))
        try:
            return self._compose_recommendations(await self._recommendations_task)
        finally:
            self._recommendations_task = None

    async def _fetch_dynamic_recommendations(self, sources: List, stale: Optional[Dict[str, List[Dict]]]) -> Dict[str, List[Dict]]:
        try:
            # 1. Fetch collections concurrently
            popular_task = self._fetch_collection(self.flathub_popular_url)
            trending_task = self._fetch_collection(self.flathub_trending_url)

            popular, trending = await asyncio.gather(popular_task, trending_task)

            # 2. Personalization (For You)
            for_you = []
            tags = self.habit_tracker.get_recommendation_tags()
            if tags:
                # Search for apps matching tags
                search_url = "https://flathub.org/api/v2/search"
                tag_tasks = []
                for tag in tags[:3]: # Limit to top 3 tags to avoid over-requesting
                    tag_tasks.append(self.session.post(search_url, json={"query": tag}, timeout=5))

                search_resps = await asyncio.gather(*tag_tasks, return_exceptions=True)
                for resp in search_resps:
                    if isinstance(resp, aiohttp.ClientResponse) and resp.status == 200:
                        search_data = await resp.json()
                        hits = search_data.get("hits", [])
                        for hit in hits[:5]:
                            for_you.append({
                                "name": hit.get("name", "Unknown"),
                                "id": hit.get("app_id"),
                                "description": hit.get("summary", ""),
                                "source": "Flatpak",
                                "icon": hit.get("iconDesktopUrl") or hit.get("iconMobileUrl"),
                                "installed": False,
                                "primary_source": "Flatpak",
                                "version": "N/A",
                                "variants": [{"source": "Flatpak", "version": "N/A"}]
                            })

            # 3. Enrich top items for each category
            async def _enrich_item(item):
                if not item.get('id'): return
                details = await self.get_details(item['id'])
                if details:
                    item['icon'] = details.get('icon') or item.get('icon')
                    item['screenshots'] = details.get('screenshots') or []
                    item['description'] = details.get('description') or item.get('description')

            # Enrich featured + first few items to ensure quality
            # Deduplication of network requests is handled internally by get_details coalescing
            featured = self._featured_apps()
            enrich_list = featured + popular[:5] + trending[:5] + for_you[:5]
            await asyncio.gather(*[_enrich_item(item) for item in enrich_list])

            # Deduplicate For You from others
            seen_ids = {app['id'] for app in popular + trending}
            for_you = [app for app in for_you if app['id'] not in seen_ids]

            result = {"featured": featured, "trending": trending[:15], "for_you": for_you[:15]}

            # Merge recommendations from other sources
            if sources:
                tasks = [src.get_recommendations() for src in sources if hasattr(src, "get_recommendations")]
                source_recs = await asyncio.gather(*tasks, return_exceptions=True)
                for rec in source_recs:
                    if isinstance(rec, dict):
                        result["trending"].extend(rec.get("trending", []))
                        result["for_you"].extend(rec.get("for_you", []))

            await self._save_cache(result)
            return result

        except Exception as e:
            import sys
            sys.stderr.write(f"[RecommendationManager] Error: {e}\n")
            return stale or {"trending": [], "for_you": []}

    async def get_category_apps(self, category: str, use_network: bool = True) -> List[Dict]:
        """Fetch popular apps for a specific category from Flathub with caching and deduplication"""
        # 1. Check cache (TTL 24 hours)
        cache_entry = self._metadata_cache.get("category_apps", {}).get(category)
        if cache_entry and time.time() - cache_entry.get("timestamp", 0) < 86400:
            return cache_entry.get("data", [])

        if not use_network:
            return []

        # 2. Deduplicate concurrent requests for the same category
        task_key = f"category:{category}"
        if task_key in self._pending_tasks:
            return await self._pending_tasks[task_key]

        if self.backend:
            task = self.backend.create_task(self._get_category_apps_impl(category))
        else:
            task = asyncio.create_task(self._get_category_apps_impl(category))

        self._pending_tasks[task_key] = task
        try:
            return await task
        finally:
            self._pending_tasks.pop(task_key, None)

    async def _get_category_apps_impl(self, category: str) -> List[Dict]:
        """Internal implementation for network fetch of category apps"""
        url = f"https://flathub.org/api/v2/collection/category/{category}"
        try:
            apps = await self._fetch_collection(url)
            # Enrich the top 10 for better UI display
            await asyncio.gather(*[self._enrich_item(item) for item in apps[:10]])

            # Save to cache
            self._metadata_cache.setdefault("category_apps", {})[category] = {
                "timestamp": time.time(),
                "data": apps
            }
            await self._save_metadata_cache()
            return apps
        except Exception as e:
            import sys
            sys.stderr.write(f"[RecommendationManager] Category apps error: {e}\n")
            return []

    async def _enrich_item(self, item):
        if not item.get('id'): return
        details = await self.get_details(item['id'])
        if details:
            item['icon'] = details.get('icon') or item.get('icon')
            item['screenshots'] = details.get('screenshots') or []
            item['description'] = details.get('description') or item.get('description')

    async def get_details(self, app_id: str, use_network: bool = True) -> Dict:
        """Fetch rich details for a specific app (Flathub API) with caching and deduplication"""
        # 1. Check cache (TTL 24 hours)
        cache_entry = self._metadata_cache.get("app_details", {}).get(app_id)
        if cache_entry and time.time() - cache_entry.get("timestamp", 0) < 86400:
            return cache_entry.get("data", {})

        if not use_network:
            return {}

        # 2. Deduplicate concurrent requests for the same app_id
        if app_id in self._pending_tasks:
            return await self._pending_tasks[app_id]

        if self.backend:
            task = self.backend.create_task(self._get_details_impl(app_id))
        else:
            task = asyncio.create_task(self._get_details_impl(app_id))
        self._pending_tasks[app_id] = task
        try:
            return await task
        finally:
            self._pending_tasks.pop(app_id, None)

    async def _get_details_impl(self, app_id: str) -> Dict:
        """Internal implementation for network fetch of app details"""
        url = f"https://flathub.org/api/v2/appstream/{app_id}"
        try:
            headers = {
                "Accept": "application/json",
                "User-Agent": "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) OmniStore/0.1.0"
            }
            async with self.session.get(url, timeout=10, headers=headers) as resp:
                if resp.status == 200:
                    data = await resp.json()

                    # Extract high-res icon
                    icon = None
                    icons = data.get("icons", [])
                    if icons:
                        # Prefer remote icons with highest scale/width
                        icons.sort(key=lambda x: (x.get("width", 0) * (x.get("scale", 1) or 1)), reverse=True)
                        icon = icons[0].get("url")

                    # Extract screenshots
                    screenshots = []
                    for s in data.get("screenshots", []):
                        # Screenshots in V2 often have a 'sizes' list
                        sizes = s.get("sizes", [])
                        if sizes:
                            # Prefer largest size or 'orig'
                            sizes.sort(key=lambda x: int(x.get("width", 0)) if str(x.get("width", 0)).isdigit() else 0, reverse=True)
                            screenshots.append(sizes[0].get("src"))
                        else:
                            # Fallback to old format
                            for size, details in s.items():
                                if isinstance(details, dict) and "url" in details:
                                    screenshots.append(details["url"])
                                    break
                                elif isinstance(details, str) and details.startswith("http"):
                                    screenshots.append(details)
                                    break

                    result = {
                        "id": app_id,
                        "name": data.get("name") or app_id,
                        "description": data.get("description") or "",
                        "screenshots": screenshots,
                        "developer": data.get("developer_name"),
                        "homepage": data.get("urls", {}).get("homepage"),
                        "license": data.get("project_license"),
                        "icon": icon
                    }

                    # 3. Save to cache
                    self._metadata_cache["app_details"][app_id] = {
                        "timestamp": time.time(),
                        "data": result
                    }
                    await self._save_metadata_cache()
                    return result
        except Exception as e:
            import sys
            sys.stderr.write(f"[RecommendationManager] Detail Error: {e}\n")
        return {}

    async def find_metadata(self, name: str, use_network: bool = True) -> Dict:
        """Try to find metadata (icon, description) for a package name with caching and deduplication"""
        name_lower = name.lower()
        # 1. Check name mapping cache (TTL 24 hours)
        mapping_entry = self._metadata_cache.get("name_mapping", {}).get(name_lower)
        if mapping_entry and time.time() - mapping_entry.get("timestamp", 0) < 86400:
            app_id = mapping_entry.get("app_id")
            if app_id:
                return await self.get_details(app_id, use_network=use_network)
            else:
                # Negative cache hit (known not to have metadata on Flathub)
                return {}

        if not use_network:
            return {}

        # 2. Deduplicate concurrent searches for the same name
        task_key = f"search:{name_lower}"
        if task_key in self._pending_tasks:
            return await self._pending_tasks[task_key]

        if self.backend:
            task = self.backend.create_task(self._find_metadata_impl(name))
        else:
            task = asyncio.create_task(self._find_metadata_impl(name))
        self._pending_tasks[task_key] = task
        try:
            return await task
        finally:
            self._pending_tasks.pop(task_key, None)

    async def _find_metadata_impl(self, name: str) -> Dict:
        """Internal implementation for finding metadata via Flathub search"""
        name_lower = name.lower()
        search_url = "https://flathub.org/api/v2/search"
        try:
            async with self.session.post(search_url, json={"query": name}, timeout=5) as resp:
                if resp.status == 200:
                    data = await resp.json()
                    hits = data.get("hits", [])
                    if hits:
                        # Find the best match
                        for hit in hits:
                            hit_name = hit.get("name", "").lower()
                            hit_app_id = hit.get("app_id", "").lower()
                            if hit_name == name_lower or hit_app_id == name_lower or hit_app_id.endswith(f".{name_lower}"):
                                # 3. Save mapping to cache
                                self._metadata_cache["name_mapping"][name_lower] = {
                                    "timestamp": time.time(),
                                    "app_id": hit.get("app_id")
                                }
                                # Save mapping immediately so it's available for other concurrent searches
                                await self._save_metadata_cache()
                                return await self.get_details(hit.get("app_id"))

                    # 4. Negative caching: no hits found, store None to avoid repeated searches
                    self._metadata_cache["name_mapping"][name_lower] = {
                        "timestamp": time.time(),
                        "app_id": None
                    }
                    await self._save_metadata_cache()
        except Exception as e:
            import sys
            sys.stderr.write(f"[RecommendationManager] Find Metadata Error: {e}\n")
        return {}
