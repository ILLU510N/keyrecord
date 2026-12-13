const ApiCache = {
  pending: new Map(),
  legacyPrefix: 'keyrecord-api-cache:',
  legacyCleaned: false,

  cleanLegacyStorage() {
    if (this.legacyCleaned) return;
    this.legacyCleaned = true;
    try {
      const staleKeys = [];
      for (let i = 0; i < localStorage.length; i += 1) {
        const key = localStorage.key(i);
        if (key && key.indexOf(this.legacyPrefix) === 0) {
          staleKeys.push(key);
        }
      }
      staleKeys.forEach((key) => localStorage.removeItem(key));
    } catch (_) {
      // 忽略受限环境下的 localStorage 访问异常。
    }
  },

  // 飞行中同 URL Promise 去重 + 原生 HTTP ETag (If-None-Match / 304) 协商。
  async fetchJson(url) {
    this.cleanLegacyStorage();
    if (this.pending.has(url)) {
      return this.pending.get(url);
    }

    const request = fetch(url, {
      cache: 'no-cache',
      headers: { Accept: 'application/json' }
    })
      .then((response) => {
        if (!response.ok) {
          throw new Error('请求失败: ' + response.status);
        }
        return response.json();
      })
      .finally(() => {
        this.pending.delete(url);
      });

    this.pending.set(url, request);
    return request;
  },

  invalidateApi() {},
  invalidateMatching() {}
};

window.ApiCache = ApiCache;
