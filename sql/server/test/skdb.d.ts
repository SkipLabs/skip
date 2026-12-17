declare module "*build/package/skdb/dist/skdb.mjs" {
  export interface MirrorDef {
    table: string;
    expectedColumns: string;
    filterExpr?: string;
  }

  export class SKDBTable extends Array<Record<string, unknown>> {
    constructor(...rows: Record<string, unknown>[]);
  }

  export interface SKDBSyncInternal {
    connectedRemote: {
      replicationUid: string;
    };
    watermark(replicationId: string, table: string): bigint;
  }

  export interface SKDBInstance {
    currentUser: string;
    skdbSync: SKDBSyncInternal;
    connect(
      db: string,
      user: string,
      key: CryptoKey,
      endpoint: string,
    ): Promise<void>;
    mirror(...defs: MirrorDef[]): Promise<void>;
    exec(query: string, params?: Record<string, unknown>): Promise<SKDBTable>;
    watch(
      query: string,
      params: Record<string, unknown>,
      onChange: (rows: SKDBTable) => void,
    ): Promise<unknown>;
  }

  export function createSkdb(options?: {
    asWorker?: boolean;
  }): Promise<SKDBInstance>;
}
